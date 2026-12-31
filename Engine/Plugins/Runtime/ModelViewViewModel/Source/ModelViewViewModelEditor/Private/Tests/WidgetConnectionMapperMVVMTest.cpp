// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS

#include "WidgetAnalysis/WidgetMVVMAnalysisExtension.h"
#include "WidgetAnalysisMVVMTestFixtures.h"
#include "WidgetAnalysisMVVMTestFlags.h"
#include "WidgetBlueprintEditorSubsystem.h"

#include "AssetRegistry/AssetRegistryModule.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "Blueprint/WidgetTree.h"
#include "Components/Button.h"
#include "Components/TextBlock.h"
#include "Components/VerticalBox.h"
#include "Editor.h"
#include "EdGraph/EdGraph.h"
#include "EdGraphSchema_K2.h"
#include "Engine/Blueprint.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "K2Node_AddDelegate.h"
#include "K2Node_ComponentBoundEvent.h"
#include "K2Node_FormatText.h"
#include "K2Node_VariableGet.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Kismet/KismetTextLibrary.h"
#include "HAL/PlatformTime.h"
#include "Misc/AutomationTest.h"
#include "Misc/PackageName.h"
#include "Misc/ScopeExit.h"
#include "MVVMBlueprintFunctionReference.h"
#include "MVVMBlueprintPin.h"
#include "MVVMBlueprintView.h"
#include "MVVMBlueprintViewBinding.h"
#include "MVVMBlueprintViewConversionFunction.h"
#include "MVVMBlueprintViewEvent.h"
#include "MVVMEditorSubsystem.h"
#include "MVVMPropertyPath.h"
#include "MVVMViewModelBase.h"
#include "Tests/ScopedFakePackageSave.h"
#include "Types/MVVMFieldVariant.h"
#include "UObject/Package.h"
#include "UObject/SavePackage.h"
#include "UObject/UObjectHash.h"
#include "WidgetBlueprint.h"

BEGIN_DEFINE_SPEC(
	FWidgetConnectionMapperMVVMTest,
	"System.Plugins.MVVM.WidgetAnalysis.ConnectionMap",
	WidgetAnalysisMVVMTest::Flags)

UWidgetBlueprint* TestBP = nullptr;
int32 TestCounter = 0;

/** GEditor's MVVM editor subsystem, or nullptr. Every It that needs it checks and early-outs. */
UMVVMEditorSubsystem* GetMVVMSubsystem();

/** Creates and compiles a fresh Blueprint ViewModel class parented to
 *  UWidgetConnectionMapperTestViewModel, so it has a real on-disk-saveable package identity
 *  (unlike a plain native ViewModel class, which has no referencers to find). Returns nullptr on
 *  failure. */
UBlueprint* MakeViewModelBlueprint(const TCHAR* NamePrefix);

/** Saves Asset's package to a real file under WidgetAnalysisMVVMTest::TestMountPoint and
 *  appends the saved path to OutSavedFilePaths, so a later IAssetRegistry::ScanFilesSynchronous
 *  call can pick up its dependency edges. An in-memory-only package has none. */
void SaveTestPackage(UObject* Asset, TArray<FString>& OutSavedFilePaths);

/** Binds ViewModelId's TestField to TestBP's "Solo" TextDestination through Conv_IntToText, the way
 *  the MVVM editor does: the conversion owns the input and SourcePath stays empty. Returns false,
 *  having reported why, if the binding couldn't be set up. */
bool AddConvertedTestFieldBinding(UMVVMEditorSubsystem* Subsystem, FGuid ViewModelId);

END_DEFINE_SPEC(FWidgetConnectionMapperMVVMTest)

UMVVMEditorSubsystem* FWidgetConnectionMapperMVVMTest::GetMVVMSubsystem()
{
	return GEditor ? GEditor->GetEditorSubsystem<UMVVMEditorSubsystem>() : nullptr;
}

UBlueprint* FWidgetConnectionMapperMVVMTest::MakeViewModelBlueprint(const TCHAR* NamePrefix)
{
	const FString Name = FString::Printf(TEXT("%s%d"), NamePrefix, TestCounter++);
	const FString PackagePath = WidgetAnalysisMVVMTest::TestMountPoint / Name;
	UPackage* Package = CreatePackage(*PackagePath);

	UBlueprint* ViewModelBP = FKismetEditorUtilities::CreateBlueprint(
		UWidgetConnectionMapperTestViewModel::StaticClass(), Package, FName(*Name), BPTYPE_Normal,
		UBlueprint::StaticClass(), UBlueprintGeneratedClass::StaticClass());
	if (ViewModelBP)
	{
		ViewModelBP->SetFlags(RF_Public | RF_Standalone);
		FKismetEditorUtilities::CompileBlueprint(ViewModelBP);
	}
	return ViewModelBP;
}

void FWidgetConnectionMapperMVVMTest::SaveTestPackage(UObject* Asset, TArray<FString>& OutSavedFilePaths)
{
	if (!Asset)
	{
		return;
	}

	// Avoids a spurious ValidateOnSave ensure on transient test assets.
	if (const UClass* SettingsClass = FindObject<UClass>(nullptr, TEXT("/Script/DataValidation.DataValidationSettings")))
	{
		if (const FBoolProperty* ValidateOnSave = FindFProperty<FBoolProperty>(SettingsClass, TEXT("bValidateOnSave")))
		{
			ValidateOnSave->SetPropertyValue_InContainer(SettingsClass->GetDefaultObject(), false);
		}
	}

	Asset->SetFlags(RF_Public | RF_Standalone);
	UPackage* Package = Asset->GetOutermost();
	Package->MarkPackageDirty();

	const FString Filename = FPackageName::LongPackageNameToFilename(Package->GetName(), FPackageName::GetAssetPackageExtension());
	FSavePackageArgs SaveArgs;
	SaveArgs.TopLevelFlags = RF_Public | RF_Standalone;
	if (UPackage::SavePackage(Package, Asset, *Filename, SaveArgs))
	{
		OutSavedFilePaths.Add(Filename);
	}
}

bool FWidgetConnectionMapperMVVMTest::AddConvertedTestFieldBinding(UMVVMEditorSubsystem* Subsystem, FGuid ViewModelId)
{
	FProperty* TestFieldProperty = UWidgetConnectionMapperTestViewModel::StaticClass()->FindPropertyByName(TEXT("TestField"));
	FProperty* TextDestinationProperty = UWidgetConnectionMapperTestWidget::StaticClass()->FindPropertyByName(TEXT("TextDestination"));
	const UFunction* ConversionFunction = UKismetTextLibrary::StaticClass()->FindFunctionByName(GET_FUNCTION_NAME_CHECKED(UKismetTextLibrary, Conv_IntToText));
	TestNotNull(TEXT("TestField property exists"), TestFieldProperty);
	TestNotNull(TEXT("TextDestination property exists"), TextDestinationProperty);
	TestNotNull(TEXT("Conv_IntToText exists"), ConversionFunction);
	if (!TestFieldProperty || !TextDestinationProperty || !ConversionFunction)
	{
		return false;
	}

	FMVVMBlueprintViewBinding& Binding = Subsystem->AddBinding(TestBP);
	Binding.BindingType = EMVVMBindingMode::OneWayToDestination;
	Binding.DestinationPath.SetWidgetName(TEXT("Solo"));
	Binding.DestinationPath.AppendPropertyPath(TestBP, UE::MVVM::FMVVMConstFieldVariant(TextDestinationProperty));
	Subsystem->SetSourceToDestinationConversionFunction(TestBP, Binding, FMVVMBlueprintFunctionReference(TestBP, ConversionFunction));

	FMVVMBlueprintPropertyPath TestFieldPath;
	TestFieldPath.SetViewModelId(ViewModelId);
	TestFieldPath.AppendPropertyPath(TestBP, UE::MVVM::FMVVMConstFieldVariant(TestFieldProperty));
	const FName ValuePinName(TEXT("Value"));
	Subsystem->SetPathForConversionFunctionArgument(TestBP, Binding, FMVVMBlueprintPinId(MakeArrayView(&ValuePinName, 1)), TestFieldPath, /*bSourceToDestination=*/true);

	TestNotNull(TEXT("conversion function assigned"), Binding.Conversion.GetConversionFunction(/*bSourceToDestination=*/true));
	return TestTrue(TEXT("precondition: SourcePath is empty once a conversion is assigned"), Binding.SourcePath.GetFieldPaths().IsEmpty());
}

void FWidgetConnectionMapperMVVMTest::Define()
{
	BeforeEach([this]()
	{
		WidgetAnalysisMVVMTest::RegisterTestMountPoint();
	});
	AfterEach([this]()
	{
		TestBP = nullptr;
		WidgetAnalysisMVVMTest::UnregisterTestMountPoint();
	});

	Describe("GetWidgetConnectionMap VMFieldBinding rows", [this]()
	{
		It("an enabled, type-compatible VM field binding reports Connected", [this]()
		{
			TestBP = WidgetAnalysisMVVMTest::MakeEmptyWidgetBlueprintForTest(TEXT("WBP_ConnMapperTest_"), TestCounter);
			UWidgetConnectionMapperTestWidget* Widget = TestBP->WidgetTree->ConstructWidget<UWidgetConnectionMapperTestWidget>(UWidgetConnectionMapperTestWidget::StaticClass(), TEXT("Solo"));
			TestBP->WidgetTree->RootWidget = Widget;

			UMVVMEditorSubsystem* Subsystem = GetMVVMSubsystem();
			TestNotNull(TEXT("MVVM editor subsystem available"), Subsystem);
			if (!Subsystem)
			{
				return;
			}
			Subsystem->RequestView(TestBP);
			const FGuid ViewModelId = Subsystem->AddViewModel(TestBP, UWidgetConnectionMapperTestViewModel::StaticClass());

			FProperty* TestFieldProperty = UWidgetConnectionMapperTestViewModel::StaticClass()->FindPropertyByName(TEXT("TestField"));
			FProperty* IntDestinationProperty = UWidgetConnectionMapperTestWidget::StaticClass()->FindPropertyByName(TEXT("IntDestination"));
			TestNotNull(TEXT("TestField property exists"), TestFieldProperty);
			TestNotNull(TEXT("IntDestination property exists"), IntDestinationProperty);
			if (!TestFieldProperty || !IntDestinationProperty)
			{
				return;
			}

			FMVVMBlueprintViewBinding& Binding = Subsystem->AddBinding(TestBP);
			Binding.BindingType = EMVVMBindingMode::OneWayToDestination;
			Binding.SourcePath.SetViewModelId(ViewModelId);
			Binding.SourcePath.AppendPropertyPath(TestBP, UE::MVVM::FMVVMConstFieldVariant(TestFieldProperty));
			Binding.DestinationPath.SetWidgetName(TEXT("Solo"));
			Binding.DestinationPath.AppendPropertyPath(TestBP, UE::MVVM::FMVVMConstFieldVariant(IntDestinationProperty));

			const FWidgetConnectionMapResult Result = UWidgetBlueprintEditorSubsystem::Get()->GetWidgetConnectionMap(TestBP);

			const FWidgetConnectionEntry* Row = Result.Connections.FindByPredicate([](const FWidgetConnectionEntry& Entry)
			{
				return Entry.Kind == EWidgetConnectionKind::VMFieldBinding && Entry.ConnectionName == TEXT("TestField");
			});
			TestNotNull(TEXT("TestField row found"), Row);
			if (!Row)
			{
				return;
			}
			TestTrue(TEXT("status is Connected"), Row->Status == EWidgetConnectionStatus::Connected);
			TestEqual(TEXT("widget"), Row->Widget, FString(TEXT("Solo")));
		});

		It("a child widget's binding to a ViewModel declared on its parent Widget Blueprint reports Connected", [this]()
		{
			UMVVMEditorSubsystem* Subsystem = GetMVVMSubsystem();
			TestNotNull(TEXT("MVVM editor subsystem available"), Subsystem);
			if (!Subsystem)
			{
				return;
			}

			// The parent declares the ViewModel and has no widget tree; the child doesn't redeclare it.
			UWidgetBlueprint* ParentBP = WidgetAnalysisMVVMTest::MakeEmptyWidgetBlueprintForTest(TEXT("WBP_ConnMapperTestParent_"), TestCounter);
			Subsystem->RequestView(ParentBP);
			const FGuid ViewModelId = Subsystem->AddViewModel(ParentBP, UWidgetConnectionMapperTestViewModel::StaticClass());
			FKismetEditorUtilities::CompileBlueprint(ParentBP, EBlueprintCompileOptions::SkipSave | EBlueprintCompileOptions::SkipGarbageCollection);
			TestNotNull(TEXT("parent generated class"), ParentBP->GeneratedClass.Get());
			if (!ParentBP->GeneratedClass)
			{
				return;
			}

			const FString ChildName = FString::Printf(TEXT("WBP_ConnMapperTestChild_%d"), TestCounter++);
			UPackage* ChildPackage = CreatePackage(*(WidgetAnalysisMVVMTest::TestMountPoint / ChildName));
			TestBP = UWidgetBlueprintEditorSubsystem::CreateWidgetBlueprint(
				ChildPackage, FName(*ChildName), BPTYPE_Normal,
				TSubclassOf<UUserWidget>(ParentBP->GeneratedClass.Get()), nullptr, NAME_None, /*bRegisterAndCompile=*/false);
			TestNotNull(TEXT("child widget blueprint"), TestBP);
			if (!TestBP)
			{
				return;
			}
			UWidgetConnectionMapperTestWidget* Widget = TestBP->WidgetTree->ConstructWidget<UWidgetConnectionMapperTestWidget>(UWidgetConnectionMapperTestWidget::StaticClass(), TEXT("Solo"));
			TestBP->WidgetTree->RootWidget = Widget;

			UMVVMBlueprintView* ChildView = Subsystem->RequestView(TestBP);
			TestNotNull(TEXT("child view"), ChildView);
			if (!ChildView)
			{
				return;
			}
			TestEqual(TEXT("precondition: the child doesn't declare the ViewModel"), ChildView->GetViewModels().Num(), 0);

			FProperty* TestFieldProperty = UWidgetConnectionMapperTestViewModel::StaticClass()->FindPropertyByName(TEXT("TestField"));
			FProperty* IntDestinationProperty = UWidgetConnectionMapperTestWidget::StaticClass()->FindPropertyByName(TEXT("IntDestination"));
			TestNotNull(TEXT("TestField property exists"), TestFieldProperty);
			TestNotNull(TEXT("IntDestination property exists"), IntDestinationProperty);
			if (!TestFieldProperty || !IntDestinationProperty)
			{
				return;
			}

			FMVVMBlueprintViewBinding& Binding = Subsystem->AddBinding(TestBP);
			Binding.BindingType = EMVVMBindingMode::OneWayToDestination;
			Binding.SourcePath.SetViewModelId(ViewModelId);
			Binding.SourcePath.AppendPropertyPath(TestBP, UE::MVVM::FMVVMConstFieldVariant(TestFieldProperty));
			Binding.DestinationPath.SetWidgetName(TEXT("Solo"));
			Binding.DestinationPath.AppendPropertyPath(TestBP, UE::MVVM::FMVVMConstFieldVariant(IntDestinationProperty));

			const FWidgetConnectionMapResult Result = UWidgetBlueprintEditorSubsystem::Get()->GetWidgetConnectionMap(TestBP);

			TArray<const FWidgetConnectionEntry*> TestFieldRows;
			for (const FWidgetConnectionEntry& Entry : Result.Connections)
			{
				if (Entry.Kind == EWidgetConnectionKind::VMFieldBinding && Entry.ConnectionName == TEXT("TestField"))
				{
					TestFieldRows.Add(&Entry);
				}
			}
			TestEqual(TEXT("one TestField row: the binding, no Unconnected fallback row"), TestFieldRows.Num(), 1);
			if (TestFieldRows.Num() != 1)
			{
				return;
			}
			TestTrue(TEXT("status is Connected, not Misconfigured"), TestFieldRows[0]->Status == EWidgetConnectionStatus::Connected);
			TestFalse(TEXT("row names the inherited ViewModel"), TestFieldRows[0]->ViewModel.IsEmpty());
			TestEqual(TEXT("widget"), TestFieldRows[0]->Widget, FString(TEXT("Solo")));
		});

		It("an inherited ViewModel field bound only by a disabled parent binding reports Unconnected in the child", [this]()
		{
			UMVVMEditorSubsystem* Subsystem = GetMVVMSubsystem();
			TestNotNull(TEXT("MVVM editor subsystem available"), Subsystem);
			if (!Subsystem)
			{
				return;
			}

			UWidgetBlueprint* ParentBP = WidgetAnalysisMVVMTest::MakeEmptyWidgetBlueprintForTest(TEXT("WBP_ConnMapperTestParent_"), TestCounter);
			UWidgetConnectionMapperTestWidget* ParentWidget = ParentBP->WidgetTree->ConstructWidget<UWidgetConnectionMapperTestWidget>(UWidgetConnectionMapperTestWidget::StaticClass(), TEXT("Solo"));
			ParentBP->WidgetTree->RootWidget = ParentWidget;
			Subsystem->RequestView(ParentBP);
			const FGuid ViewModelId = Subsystem->AddViewModel(ParentBP, UWidgetConnectionMapperTestViewModel::StaticClass());

			FProperty* TestFieldProperty = UWidgetConnectionMapperTestViewModel::StaticClass()->FindPropertyByName(TEXT("TestField"));
			FProperty* IntDestinationProperty = UWidgetConnectionMapperTestWidget::StaticClass()->FindPropertyByName(TEXT("IntDestination"));
			TestNotNull(TEXT("TestField property exists"), TestFieldProperty);
			TestNotNull(TEXT("IntDestination property exists"), IntDestinationProperty);
			if (!TestFieldProperty || !IntDestinationProperty)
			{
				return;
			}

			FMVVMBlueprintViewBinding& ParentBinding = Subsystem->AddBinding(ParentBP);
			ParentBinding.BindingType = EMVVMBindingMode::OneWayToDestination;
			ParentBinding.SourcePath.SetViewModelId(ViewModelId);
			ParentBinding.SourcePath.AppendPropertyPath(ParentBP, UE::MVVM::FMVVMConstFieldVariant(TestFieldProperty));
			ParentBinding.DestinationPath.SetWidgetName(TEXT("Solo"));
			ParentBinding.DestinationPath.AppendPropertyPath(ParentBP, UE::MVVM::FMVVMConstFieldVariant(IntDestinationProperty));
			ParentBinding.bEnabled = false;

			FKismetEditorUtilities::CompileBlueprint(ParentBP, EBlueprintCompileOptions::SkipSave | EBlueprintCompileOptions::SkipGarbageCollection);
			TestNotNull(TEXT("parent generated class"), ParentBP->GeneratedClass.Get());
			if (!ParentBP->GeneratedClass)
			{
				return;
			}

			const FString ChildName = FString::Printf(TEXT("WBP_ConnMapperTestChild_%d"), TestCounter++);
			UPackage* ChildPackage = CreatePackage(*(WidgetAnalysisMVVMTest::TestMountPoint / ChildName));
			TestBP = UWidgetBlueprintEditorSubsystem::CreateWidgetBlueprint(
				ChildPackage, FName(*ChildName), BPTYPE_Normal,
				TSubclassOf<UUserWidget>(ParentBP->GeneratedClass.Get()), nullptr, NAME_None, /*bRegisterAndCompile=*/false);
			TestNotNull(TEXT("child widget blueprint"), TestBP);
			if (!TestBP)
			{
				return;
			}
			TestNotNull(TEXT("child view"), Subsystem->RequestView(TestBP));

			const FWidgetConnectionMapResult Result = UWidgetBlueprintEditorSubsystem::Get()->GetWidgetConnectionMap(TestBP);

			const FWidgetConnectionEntry* Row = Result.Connections.FindByPredicate([](const FWidgetConnectionEntry& Entry)
			{
				return Entry.Kind == EWidgetConnectionKind::VMFieldBinding && Entry.ConnectionName == TEXT("TestField");
			});
			TestNotNull(TEXT("TestField row found"), Row);
			if (!Row)
			{
				return;
			}
			TestTrue(TEXT("status is Unconnected"), Row->Status == EWidgetConnectionStatus::Unconnected);
		});

		It("a VM field binding whose destination is a SelfContext class member variable reports the handler name in TargetVariable, not a blank Widget", [this]()
		{
			TestBP = WidgetAnalysisMVVMTest::MakeEmptyWidgetBlueprintForTest(TEXT("WBP_ConnMapperTest_"), TestCounter);

			FEdGraphPinType IntPinType;
			IntPinType.PinCategory = UEdGraphSchema_K2::PC_Int;
			TestTrue(TEXT("Blueprint-only int member variable added to TestBP"),
				FBlueprintEditorUtils::AddMemberVariable(TestBP, TEXT("MyIntHandler"), IntPinType));
			FKismetEditorUtilities::CompileBlueprint(TestBP);
			TestNotNull(TEXT("TestBP has a GeneratedClass"), TestBP->GeneratedClass.Get());
			if (!TestBP->GeneratedClass)
			{
				return;
			}

			UMVVMEditorSubsystem* Subsystem = GetMVVMSubsystem();
			TestNotNull(TEXT("MVVM editor subsystem available"), Subsystem);
			if (!Subsystem)
			{
				return;
			}
			Subsystem->RequestView(TestBP);
			const FGuid ViewModelId = Subsystem->AddViewModel(TestBP, UWidgetConnectionMapperTestViewModel::StaticClass());

			FProperty* TestFieldProperty = UWidgetConnectionMapperTestViewModel::StaticClass()->FindPropertyByName(TEXT("TestField"));
			FProperty* HandlerProperty = TestBP->GeneratedClass->FindPropertyByName(TEXT("MyIntHandler"));
			TestNotNull(TEXT("TestField property exists"), TestFieldProperty);
			TestNotNull(TEXT("MyIntHandler property exists on the generated class"), HandlerProperty);
			if (!TestFieldProperty || !HandlerProperty)
			{
				return;
			}

			FMVVMBlueprintViewBinding& Binding = Subsystem->AddBinding(TestBP);
			Binding.BindingType = EMVVMBindingMode::OneWayToDestination;
			Binding.SourcePath.SetViewModelId(ViewModelId);
			Binding.SourcePath.AppendPropertyPath(TestBP, UE::MVVM::FMVVMConstFieldVariant(TestFieldProperty));
			Binding.DestinationPath.SetSelfContext();
			Binding.DestinationPath.AppendPropertyPath(TestBP, UE::MVVM::FMVVMConstFieldVariant(HandlerProperty));

			const FWidgetConnectionMapResult Result = UWidgetBlueprintEditorSubsystem::Get()->GetWidgetConnectionMap(TestBP);

			const FWidgetConnectionEntry* Row = Result.Connections.FindByPredicate([](const FWidgetConnectionEntry& Entry)
			{
				return Entry.Kind == EWidgetConnectionKind::VMFieldBinding && Entry.ConnectionName == TEXT("TestField");
			});
			TestNotNull(TEXT("TestField row found"), Row);
			if (!Row)
			{
				return;
			}
			TestEqual(TEXT("Widget is empty since the destination is not a widget-tree property"), Row->Widget, FString());
			TestEqual(TEXT("TargetVariable names the SelfContext handler"), Row->TargetVariable, FString(TEXT("MyIntHandler")));
		});

		It("a disabled VM field binding reports Unconnected", [this]()
		{
			TestBP = WidgetAnalysisMVVMTest::MakeEmptyWidgetBlueprintForTest(TEXT("WBP_ConnMapperTest_"), TestCounter);
			UWidgetConnectionMapperTestWidget* Widget = TestBP->WidgetTree->ConstructWidget<UWidgetConnectionMapperTestWidget>(UWidgetConnectionMapperTestWidget::StaticClass(), TEXT("Solo"));
			TestBP->WidgetTree->RootWidget = Widget;

			UMVVMEditorSubsystem* Subsystem = GetMVVMSubsystem();
			TestNotNull(TEXT("MVVM editor subsystem available"), Subsystem);
			if (!Subsystem)
			{
				return;
			}
			Subsystem->RequestView(TestBP);
			const FGuid ViewModelId = Subsystem->AddViewModel(TestBP, UWidgetConnectionMapperTestViewModel::StaticClass());

			FProperty* TestFieldProperty = UWidgetConnectionMapperTestViewModel::StaticClass()->FindPropertyByName(TEXT("TestField"));
			FProperty* IntDestinationProperty = UWidgetConnectionMapperTestWidget::StaticClass()->FindPropertyByName(TEXT("IntDestination"));
			if (!TestFieldProperty || !IntDestinationProperty)
			{
				return;
			}

			FMVVMBlueprintViewBinding& Binding = Subsystem->AddBinding(TestBP);
			Binding.BindingType = EMVVMBindingMode::OneWayToDestination;
			Binding.SourcePath.SetViewModelId(ViewModelId);
			Binding.SourcePath.AppendPropertyPath(TestBP, UE::MVVM::FMVVMConstFieldVariant(TestFieldProperty));
			Binding.DestinationPath.SetWidgetName(TEXT("Solo"));
			Binding.DestinationPath.AppendPropertyPath(TestBP, UE::MVVM::FMVVMConstFieldVariant(IntDestinationProperty));
			Binding.bEnabled = false;

			const FWidgetConnectionMapResult Result = UWidgetBlueprintEditorSubsystem::Get()->GetWidgetConnectionMap(TestBP);

			const FWidgetConnectionEntry* Row = Result.Connections.FindByPredicate([](const FWidgetConnectionEntry& Entry)
			{
				return Entry.Kind == EWidgetConnectionKind::VMFieldBinding && Entry.ConnectionName == TEXT("TestField");
			});
			TestNotNull(TEXT("TestField row found"), Row);
			if (!Row)
			{
				return;
			}
			TestTrue(TEXT("status is Unconnected"), Row->Status == EWidgetConnectionStatus::Unconnected);
		});

		It("an enabled but uncompiled VM field binding reports Unconnected", [this]()
		{
			TestBP = WidgetAnalysisMVVMTest::MakeEmptyWidgetBlueprintForTest(TEXT("WBP_ConnMapperTest_"), TestCounter);
			UWidgetConnectionMapperTestWidget* Widget = TestBP->WidgetTree->ConstructWidget<UWidgetConnectionMapperTestWidget>(UWidgetConnectionMapperTestWidget::StaticClass(), TEXT("Solo"));
			TestBP->WidgetTree->RootWidget = Widget;

			UMVVMEditorSubsystem* Subsystem = GetMVVMSubsystem();
			TestNotNull(TEXT("MVVM editor subsystem available"), Subsystem);
			if (!Subsystem)
			{
				return;
			}
			Subsystem->RequestView(TestBP);
			const FGuid ViewModelId = Subsystem->AddViewModel(TestBP, UWidgetConnectionMapperTestViewModel::StaticClass());

			FProperty* TestFieldProperty = UWidgetConnectionMapperTestViewModel::StaticClass()->FindPropertyByName(TEXT("TestField"));
			FProperty* IntDestinationProperty = UWidgetConnectionMapperTestWidget::StaticClass()->FindPropertyByName(TEXT("IntDestination"));
			if (!TestFieldProperty || !IntDestinationProperty)
			{
				return;
			}

			FMVVMBlueprintViewBinding& Binding = Subsystem->AddBinding(TestBP);
			Binding.BindingType = EMVVMBindingMode::OneWayToDestination;
			Binding.SourcePath.SetViewModelId(ViewModelId);
			Binding.SourcePath.AppendPropertyPath(TestBP, UE::MVVM::FMVVMConstFieldVariant(TestFieldProperty));
			Binding.DestinationPath.SetWidgetName(TEXT("Solo"));
			Binding.DestinationPath.AppendPropertyPath(TestBP, UE::MVVM::FMVVMConstFieldVariant(IntDestinationProperty));
			Binding.bCompile = false;

			const FWidgetConnectionMapResult Result = UWidgetBlueprintEditorSubsystem::Get()->GetWidgetConnectionMap(TestBP);

			const FWidgetConnectionEntry* Row = Result.Connections.FindByPredicate([](const FWidgetConnectionEntry& Entry)
			{
				return Entry.Kind == EWidgetConnectionKind::VMFieldBinding && Entry.ConnectionName == TEXT("TestField");
			});
			TestNotNull(TEXT("TestField row found"), Row);
			if (!Row)
			{
				return;
			}
			TestTrue(TEXT("status is Unconnected"), Row->Status == EWidgetConnectionStatus::Unconnected);
		});

		It("a VM field binding whose ViewModel context has a missing/unresolved class reports Misconfigured/Unknown, not Connected", [this]()
		{
			// Null ViewModel class only exists live on a dirty Blueprint; set via raw field write to avoid a recompile.
			TestBP = WidgetAnalysisMVVMTest::MakeEmptyWidgetBlueprintForTest(TEXT("WBP_ConnMapperTest_"), TestCounter);
			UWidgetConnectionMapperTestWidget* Widget = TestBP->WidgetTree->ConstructWidget<UWidgetConnectionMapperTestWidget>(UWidgetConnectionMapperTestWidget::StaticClass(), TEXT("Solo"));
			TestBP->WidgetTree->RootWidget = Widget;

			UMVVMEditorSubsystem* Subsystem = GetMVVMSubsystem();
			TestNotNull(TEXT("MVVM editor subsystem available"), Subsystem);
			if (!Subsystem)
			{
				return;
			}
			UMVVMBlueprintView* View = Subsystem->RequestView(TestBP);
			TestNotNull(TEXT("view"), View);
			if (!View)
			{
				return;
			}
			const FGuid ViewModelId = Subsystem->AddViewModel(TestBP, UWidgetConnectionMapperTestViewModel::StaticClass());

			FProperty* TestFieldProperty = UWidgetConnectionMapperTestViewModel::StaticClass()->FindPropertyByName(TEXT("TestField"));
			FProperty* IntDestinationProperty = UWidgetConnectionMapperTestWidget::StaticClass()->FindPropertyByName(TEXT("IntDestination"));
			TestNotNull(TEXT("TestField property exists"), TestFieldProperty);
			TestNotNull(TEXT("IntDestination property exists"), IntDestinationProperty);
			if (!TestFieldProperty || !IntDestinationProperty)
			{
				return;
			}

			FMVVMBlueprintViewBinding& Binding = Subsystem->AddBinding(TestBP);
			Binding.BindingType = EMVVMBindingMode::OneWayToDestination;
			Binding.SourcePath.SetViewModelId(ViewModelId);
			Binding.SourcePath.AppendPropertyPath(TestBP, UE::MVVM::FMVVMConstFieldVariant(TestFieldProperty));
			Binding.DestinationPath.SetWidgetName(TEXT("Solo"));
			Binding.DestinationPath.AppendPropertyPath(TestBP, UE::MVVM::FMVVMConstFieldVariant(IntDestinationProperty));

			FMVVMBlueprintViewModelContext* MutableContext = View->FindViewModel(ViewModelId);
			TestNotNull(TEXT("context found for mutation"), MutableContext);
			if (!MutableContext)
			{
				return;
			}
			MutableContext->NotifyFieldValueClass = nullptr;
			TestNull(TEXT("precondition: context's ViewModel class is now unresolved"), MutableContext->GetViewModelClass());

			const FWidgetConnectionMapResult Result = UWidgetBlueprintEditorSubsystem::Get()->GetWidgetConnectionMap(TestBP);

			const FWidgetConnectionEntry* Row = Result.Connections.FindByPredicate([](const FWidgetConnectionEntry& Entry)
			{
				return Entry.Kind == EWidgetConnectionKind::VMFieldBinding && Entry.ConnectionName == TEXT("TestField");
			});
			TestNotNull(TEXT("TestField row found"), Row);
			if (!Row)
			{
				return;
			}
			TestTrue(TEXT("status is Misconfigured, not a false-positive Connected"), Row->Status == EWidgetConnectionStatus::Misconfigured);
			TestTrue(TEXT("fixability is Unknown, since there is no type to check without a resolved ViewModel class"), Row->Fixability == EWidgetConnectionFixability::Unknown);
			TestTrue(TEXT("fix names the unresolved ViewModel class"), Row->Fix.Contains(TEXT("ViewModel class")));
		});

		It("an unbound VM field reports Unconnected via the reverse fallback pass", [this]()
		{
			TestBP = WidgetAnalysisMVVMTest::MakeEmptyWidgetBlueprintForTest(TEXT("WBP_ConnMapperTest_"), TestCounter);
			UTextBlock* Text = TestBP->WidgetTree->ConstructWidget<UTextBlock>(UTextBlock::StaticClass(), TEXT("Solo"));
			TestBP->WidgetTree->RootWidget = Text;

			UMVVMEditorSubsystem* Subsystem = GetMVVMSubsystem();
			TestNotNull(TEXT("MVVM editor subsystem available"), Subsystem);
			if (!Subsystem)
			{
				return;
			}
			Subsystem->RequestView(TestBP);
			Subsystem->AddViewModel(TestBP, UWidgetConnectionMapperTestViewModel::StaticClass());

			const FWidgetConnectionMapResult Result = UWidgetBlueprintEditorSubsystem::Get()->GetWidgetConnectionMap(TestBP);

			const FWidgetConnectionEntry* Row = Result.Connections.FindByPredicate([](const FWidgetConnectionEntry& Entry)
			{
				return Entry.Kind == EWidgetConnectionKind::VMFieldBinding && Entry.ConnectionName == TEXT("TestField");
			});
			TestNotNull(TEXT("TestField row found"), Row);
			if (!Row)
			{
				return;
			}
			TestTrue(TEXT("status is Unconnected"), Row->Status == EWidgetConnectionStatus::Unconnected);
			TestEqual(TEXT("declared-in names the searched scope"), Row->DeclaredIn, FString(TEXT("MVVM View")));
			TestTrue(TEXT("no destination widget for an unbound field"), Row->Widget.IsEmpty());
		});

		It("a mismatched-type VM field binding with an available conversion function reports Misconfigured/Fixable", [this]()
		{
			TestBP = WidgetAnalysisMVVMTest::MakeEmptyWidgetBlueprintForTest(TEXT("WBP_ConnMapperTest_"), TestCounter);
			UWidgetConnectionMapperTestWidget* Widget = TestBP->WidgetTree->ConstructWidget<UWidgetConnectionMapperTestWidget>(UWidgetConnectionMapperTestWidget::StaticClass(), TEXT("Solo"));
			TestBP->WidgetTree->RootWidget = Widget;

			UMVVMEditorSubsystem* Subsystem = GetMVVMSubsystem();
			TestNotNull(TEXT("MVVM editor subsystem available"), Subsystem);
			if (!Subsystem)
			{
				return;
			}
			Subsystem->RequestView(TestBP);
			const FGuid ViewModelId = Subsystem->AddViewModel(TestBP, UWidgetConnectionMapperTestViewModel::StaticClass());

			FProperty* TestFieldProperty = UWidgetConnectionMapperTestViewModel::StaticClass()->FindPropertyByName(TEXT("TestField"));
			FProperty* TextDestinationProperty = UWidgetConnectionMapperTestWidget::StaticClass()->FindPropertyByName(TEXT("TextDestination"));
			if (!TestFieldProperty || !TextDestinationProperty)
			{
				return;
			}

			FMVVMBlueprintViewBinding& Binding = Subsystem->AddBinding(TestBP);
			Binding.BindingType = EMVVMBindingMode::OneWayToDestination;
			Binding.SourcePath.SetViewModelId(ViewModelId);
			Binding.SourcePath.AppendPropertyPath(TestBP, UE::MVVM::FMVVMConstFieldVariant(TestFieldProperty));
			Binding.DestinationPath.SetWidgetName(TEXT("Solo"));
			Binding.DestinationPath.AppendPropertyPath(TestBP, UE::MVVM::FMVVMConstFieldVariant(TextDestinationProperty));

			const FWidgetConnectionMapResult Result = UWidgetBlueprintEditorSubsystem::Get()->GetWidgetConnectionMap(TestBP);

			const FWidgetConnectionEntry* Row = Result.Connections.FindByPredicate([](const FWidgetConnectionEntry& Entry)
			{
				return Entry.Kind == EWidgetConnectionKind::VMFieldBinding && Entry.ConnectionName == TEXT("TestField");
			});
			TestNotNull(TEXT("TestField row found"), Row);
			if (!Row)
			{
				return;
			}
			TestTrue(TEXT("status is Misconfigured"), Row->Status == EWidgetConnectionStatus::Misconfigured);
			TestTrue(TEXT("fixability is Fixable"), Row->Fixability == EWidgetConnectionFixability::Fixable);
			TestTrue(TEXT("fix names the conversion function the editor would assign"), Row->Fix.Contains(TEXT("'KismetTextLibrary::Conv_IntToText'")));

			{
				UE::Automation::FScopedFakePackageSave Save;
				const FWidgetConnectionMapResult ResultDuringSave = UWidgetBlueprintEditorSubsystem::Get()->GetWidgetConnectionMap(TestBP);
				const FWidgetConnectionEntry* RowDuringSave = ResultDuringSave.Connections.FindByPredicate([](const FWidgetConnectionEntry& Entry)
				{
					return Entry.Kind == EWidgetConnectionKind::VMFieldBinding && Entry.ConnectionName == TEXT("TestField");
				});
				TestNotNull(TEXT("TestField row found while a package is saving"), RowDuringSave);
				if (RowDuringSave)
				{
					TestTrue(TEXT("status is Misconfigured while a package is saving"), RowDuringSave->Status == EWidgetConnectionStatus::Misconfigured);
					TestTrue(TEXT("fixability is Unknown while a package is saving"), RowDuringSave->Fixability == EWidgetConnectionFixability::Unknown);
					TestTrue(TEXT("fix says no conversion function is searched for during a save"), RowDuringSave->Fix.Contains(TEXT("while a package is saving")));
				}
			}
		});

		It("a VM field bound through a conversion function reports one Connected row naming its ViewModel and source field", [this]()
		{
			TestBP = WidgetAnalysisMVVMTest::MakeEmptyWidgetBlueprintForTest(TEXT("WBP_ConnMapperTest_"), TestCounter);
			UWidgetConnectionMapperTestWidget* Widget = TestBP->WidgetTree->ConstructWidget<UWidgetConnectionMapperTestWidget>(UWidgetConnectionMapperTestWidget::StaticClass(), TEXT("Solo"));
			TestBP->WidgetTree->RootWidget = Widget;

			UMVVMEditorSubsystem* Subsystem = GetMVVMSubsystem();
			TestNotNull(TEXT("MVVM editor subsystem available"), Subsystem);
			if (!Subsystem)
			{
				return;
			}
			UMVVMBlueprintView* View = Subsystem->RequestView(TestBP);
			const FGuid ViewModelId = Subsystem->AddViewModel(TestBP, UWidgetConnectionMapperTestViewModel::StaticClass());
			const FMVVMBlueprintViewModelContext* ViewModelContext = View ? View->FindViewModel(ViewModelId) : nullptr;
			TestNotNull(TEXT("ViewModel context added"), ViewModelContext);
			if (!ViewModelContext || !AddConvertedTestFieldBinding(Subsystem, ViewModelId))
			{
				return;
			}

			const FWidgetConnectionMapResult Result = UWidgetBlueprintEditorSubsystem::Get()->GetWidgetConnectionMap(TestBP);

			TArray<const FWidgetConnectionEntry*> TestFieldRows;
			for (const FWidgetConnectionEntry& Entry : Result.Connections)
			{
				if (Entry.Kind == EWidgetConnectionKind::VMFieldBinding && Entry.ConnectionName == TEXT("TestField"))
				{
					TestFieldRows.Add(&Entry);
				}
			}
			TestEqual(TEXT("one TestField row: the binding, with no Unconnected duplicate"), TestFieldRows.Num(), 1);
			if (TestFieldRows.Num() != 1)
			{
				return;
			}
			const FWidgetConnectionEntry& Row = *TestFieldRows[0];
			TestTrue(TEXT("status is Connected"), Row.Status == EWidgetConnectionStatus::Connected);
			TestEqual(TEXT("ViewModel names the bound context"), Row.ViewModel, ViewModelContext->GetViewModelName().ToString());
			TestEqual(TEXT("widget"), Row.Widget, FString(TEXT("Solo")));
			TestTrue(TEXT("no fix suggested"), Row.Fix.IsEmpty());

			{
				UE::Automation::FScopedFakePackageSave Save;
				const FWidgetConnectionMapResult ResultDuringSave = UWidgetBlueprintEditorSubsystem::Get()->GetWidgetConnectionMap(TestBP);
				const FWidgetConnectionEntry* RowDuringSave = ResultDuringSave.Connections.FindByPredicate([](const FWidgetConnectionEntry& Entry)
				{
					return Entry.Kind == EWidgetConnectionKind::VMFieldBinding && Entry.ConnectionName == TEXT("TestField");
				});
				TestNotNull(TEXT("TestField row found while a package is saving"), RowDuringSave);
				if (RowDuringSave)
				{
					TestTrue(TEXT("the converted binding is still Connected while a package is saving"), RowDuringSave->Status == EWidgetConnectionStatus::Connected);
				}
			}
		});

		It("a binding converted through a K2 node reports Connected, also while a package is saving", [this]()
		{
			TestBP = WidgetAnalysisMVVMTest::MakeEmptyWidgetBlueprintForTest(TEXT("WBP_ConnMapperTest_"), TestCounter);
			UWidgetConnectionMapperTestWidget* Widget = TestBP->WidgetTree->ConstructWidget<UWidgetConnectionMapperTestWidget>(UWidgetConnectionMapperTestWidget::StaticClass(), TEXT("Solo"));
			TestBP->WidgetTree->RootWidget = Widget;

			UMVVMEditorSubsystem* Subsystem = GetMVVMSubsystem();
			TestNotNull(TEXT("MVVM editor subsystem available"), Subsystem);
			if (!Subsystem)
			{
				return;
			}
			Subsystem->RequestView(TestBP);
			Subsystem->AddViewModel(TestBP, UWidgetConnectionMapperTestViewModel::StaticClass());

			FProperty* TextDestinationProperty = UWidgetConnectionMapperTestWidget::StaticClass()->FindPropertyByName(TEXT("TextDestination"));
			TestNotNull(TEXT("TextDestination property exists"), TextDestinationProperty);
			if (!TextDestinationProperty)
			{
				return;
			}

			FMVVMBlueprintViewBinding& Binding = Subsystem->AddBinding(TestBP);
			Binding.BindingType = EMVVMBindingMode::OneWayToDestination;
			Binding.DestinationPath.SetWidgetName(TEXT("Solo"));
			Binding.DestinationPath.AppendPropertyPath(TestBP, UE::MVVM::FMVVMConstFieldVariant(TextDestinationProperty));
			Subsystem->SetSourceToDestinationConversionFunction(TestBP, Binding, FMVVMBlueprintFunctionReference(UK2Node_FormatText::StaticClass()));
			const UMVVMBlueprintViewConversionFunction* ConversionFunction = Binding.Conversion.GetConversionFunction(/*bSourceToDestination=*/true);
			TestNotNull(TEXT("conversion node assigned"), ConversionFunction);
			if (!ConversionFunction)
			{
				return;
			}
			TestTrue(TEXT("precondition: the conversion is a K2 node"), ConversionFunction->GetConversionFunction().GetType() == EMVVMBlueprintFunctionReferenceType::Node);

			const auto FindSoloRow = [](const FWidgetConnectionMapResult& Result)
			{
				return Result.Connections.FindByPredicate([](const FWidgetConnectionEntry& Entry)
				{
					return Entry.Kind == EWidgetConnectionKind::VMFieldBinding && Entry.Widget == TEXT("Solo");
				});
			};

			const FWidgetConnectionMapResult Result = UWidgetBlueprintEditorSubsystem::Get()->GetWidgetConnectionMap(TestBP);
			const FWidgetConnectionEntry* Row = FindSoloRow(Result);
			TestNotNull(TEXT("Solo binding row found"), Row);
			if (Row)
			{
				TestTrue(TEXT("status is Connected"), Row->Status == EWidgetConnectionStatus::Connected);
			}

			{
				UE::Automation::FScopedFakePackageSave Save;
				const FWidgetConnectionMapResult ResultDuringSave = UWidgetBlueprintEditorSubsystem::Get()->GetWidgetConnectionMap(TestBP);
				const FWidgetConnectionEntry* RowDuringSave = FindSoloRow(ResultDuringSave);
				TestNotNull(TEXT("Solo binding row found while a package is saving"), RowDuringSave);
				if (RowDuringSave)
				{
					TestTrue(TEXT("the node conversion is still Connected while a package is saving"), RowDuringSave->Status == EWidgetConnectionStatus::Connected);
				}
			}
		});

		It("returns no connections while the Widget Blueprint's own package is saving, on this thread or another", [this]()
		{
			TestBP = WidgetAnalysisMVVMTest::MakeEmptyWidgetBlueprintForTest(TEXT("WBP_ConnMapperTest_"), TestCounter);
			UWidgetConnectionMapperTestWidget* Widget = TestBP->WidgetTree->ConstructWidget<UWidgetConnectionMapperTestWidget>(UWidgetConnectionMapperTestWidget::StaticClass(), TEXT("Solo"));
			TestBP->WidgetTree->RootWidget = Widget;

			UMVVMEditorSubsystem* Subsystem = GetMVVMSubsystem();
			TestNotNull(TEXT("MVVM editor subsystem available"), Subsystem);
			if (!Subsystem)
			{
				return;
			}
			Subsystem->RequestView(TestBP);
			const FGuid ViewModelId = Subsystem->AddViewModel(TestBP, UWidgetConnectionMapperTestViewModel::StaticClass());
			if (!AddConvertedTestFieldBinding(Subsystem, ViewModelId))
			{
				return;
			}

			UPackage* SavingPackage = TestBP->GetPackage();
			{
				// A save on another thread marks the package without setting this thread's saving flag.
				SavingPackage->SetPackageFlags(PKG_IsSaving);
				ON_SCOPE_EXIT
				{
					SavingPackage->ClearPackageFlags(PKG_IsSaving);
				};
				const FWidgetConnectionMapResult Result = UWidgetBlueprintEditorSubsystem::Get()->GetWidgetConnectionMap(TestBP);
				TestEqual(TEXT("no connections are returned while another thread saves the package"), Result.Connections.Num(), 0);
				TestEqual(TEXT("no connections are counted while another thread saves the package"), Result.AvailableConnectionCount, 0);
			}
			{
				UE::Automation::FScopedFakePackageSave Save(SavingPackage);
				const FWidgetConnectionMapResult Result = UWidgetBlueprintEditorSubsystem::Get()->GetWidgetConnectionMap(TestBP);
				TestEqual(TEXT("no connections are returned while this thread saves the package"), Result.Connections.Num(), 0);
				TestEqual(TEXT("no connections are counted while this thread saves the package"), Result.AvailableConnectionCount, 0);
			}

			const FWidgetConnectionMapResult ResultAfterSave = UWidgetBlueprintEditorSubsystem::Get()->GetWidgetConnectionMap(TestBP);
			TestTrue(TEXT("connections are mapped once the save ends"), ResultAfterSave.Connections.Num() > 0);

			// A child reads the parent's View to resolve the ViewModel it binds to, so it is refused while the parent's package is saving.
			FKismetEditorUtilities::CompileBlueprint(TestBP);
			const FString ChildName = FString::Printf(TEXT("WBP_ConnMapperTestChild_%d"), TestCounter++);
			UWidgetBlueprint* ChildBP = UWidgetBlueprintEditorSubsystem::CreateWidgetBlueprint(
				CreatePackage(*(WidgetAnalysisMVVMTest::TestMountPoint / ChildName)), FName(*ChildName), BPTYPE_Normal,
				TSubclassOf<UUserWidget>(TestBP->GeneratedClass.Get()), nullptr, NAME_None, /*bRegisterAndCompile=*/false);
			TestNotNull(TEXT("child widget blueprint"), ChildBP);
			if (!ChildBP)
			{
				return;
			}
			ChildBP->WidgetTree->RootWidget = ChildBP->WidgetTree->ConstructWidget<UWidgetConnectionMapperTestWidget>(UWidgetConnectionMapperTestWidget::StaticClass(), TEXT("ChildSolo"));
			Subsystem->RequestView(ChildBP);
			FProperty* TestFieldProperty = UWidgetConnectionMapperTestViewModel::StaticClass()->FindPropertyByName(TEXT("TestField"));
			FProperty* IntDestinationProperty = UWidgetConnectionMapperTestWidget::StaticClass()->FindPropertyByName(TEXT("IntDestination"));
			if (!TestFieldProperty || !IntDestinationProperty)
			{
				return;
			}
			FMVVMBlueprintViewBinding& ChildBinding = Subsystem->AddBinding(ChildBP);
			ChildBinding.BindingType = EMVVMBindingMode::OneWayToDestination;
			ChildBinding.SourcePath.SetViewModelId(ViewModelId);
			ChildBinding.SourcePath.AppendPropertyPath(ChildBP, UE::MVVM::FMVVMConstFieldVariant(TestFieldProperty));
			ChildBinding.DestinationPath.SetWidgetName(TEXT("ChildSolo"));
			ChildBinding.DestinationPath.AppendPropertyPath(ChildBP, UE::MVVM::FMVVMConstFieldVariant(IntDestinationProperty));
			const auto HasConnectedChildRow = [](const FWidgetConnectionMapResult& Result)
			{
				return Result.Connections.ContainsByPredicate([](const FWidgetConnectionEntry& Entry)
				{
					return Entry.Widget == TEXT("ChildSolo") && Entry.Status == EWidgetConnectionStatus::Connected;
				});
			};
			{
				// Control: saving another package maps the child, so only the parent's saving flag differs below.
				UE::Automation::FScopedFakePackageSave Save;
				TestTrue(TEXT("the child's binding is mapped while an unrelated package is saving"),
					HasConnectedChildRow(UWidgetBlueprintEditorSubsystem::Get()->GetWidgetConnectionMap(ChildBP)));
			}
			{
				UE::Automation::FScopedFakePackageSave Save(SavingPackage);
				const FWidgetConnectionMapResult Result = UWidgetBlueprintEditorSubsystem::Get()->GetWidgetConnectionMap(ChildBP);
				TestEqual(TEXT("no connections are returned for a child while its parent's package is saving"), Result.Connections.Num(), 0);
				TestEqual(TEXT("no connections are counted for a child while its parent's package is saving"), Result.AvailableConnectionCount, 0);
			}
			const FWidgetConnectionMapResult ChildResultAfterSave = UWidgetBlueprintEditorSubsystem::Get()->GetWidgetConnectionMap(ChildBP);
			TestTrue(TEXT("the child's binding to the parent's ViewModel is mapped once the save ends"), HasConnectedChildRow(ChildResultAfterSave));
		});

		It("a mismatched-type VM field binding with no available conversion function reports Misconfigured/Unbridgeable", [this]()
		{
			TestBP = WidgetAnalysisMVVMTest::MakeEmptyWidgetBlueprintForTest(TEXT("WBP_ConnMapperTest_"), TestCounter);
			UWidgetConnectionMapperTestWidget* Widget = TestBP->WidgetTree->ConstructWidget<UWidgetConnectionMapperTestWidget>(UWidgetConnectionMapperTestWidget::StaticClass(), TEXT("Solo"));
			TestBP->WidgetTree->RootWidget = Widget;

			UMVVMEditorSubsystem* Subsystem = GetMVVMSubsystem();
			TestNotNull(TEXT("MVVM editor subsystem available"), Subsystem);
			if (!Subsystem)
			{
				return;
			}
			Subsystem->RequestView(TestBP);
			const FGuid ViewModelId = Subsystem->AddViewModel(TestBP, UWidgetConnectionMapperTestViewModel::StaticClass());

			FProperty* TestFieldProperty = UWidgetConnectionMapperTestViewModel::StaticClass()->FindPropertyByName(TEXT("TestField"));
			FProperty* ExoticDestinationProperty = UWidgetConnectionMapperTestWidget::StaticClass()->FindPropertyByName(TEXT("ExoticDestination"));
			if (!TestFieldProperty || !ExoticDestinationProperty)
			{
				return;
			}

			FMVVMBlueprintViewBinding& Binding = Subsystem->AddBinding(TestBP);
			Binding.BindingType = EMVVMBindingMode::OneWayToDestination;
			Binding.SourcePath.SetViewModelId(ViewModelId);
			Binding.SourcePath.AppendPropertyPath(TestBP, UE::MVVM::FMVVMConstFieldVariant(TestFieldProperty));
			Binding.DestinationPath.SetWidgetName(TEXT("Solo"));
			Binding.DestinationPath.AppendPropertyPath(TestBP, UE::MVVM::FMVVMConstFieldVariant(ExoticDestinationProperty));

			const FWidgetConnectionMapResult Result = UWidgetBlueprintEditorSubsystem::Get()->GetWidgetConnectionMap(TestBP);

			const FWidgetConnectionEntry* Row = Result.Connections.FindByPredicate([](const FWidgetConnectionEntry& Entry)
			{
				return Entry.Kind == EWidgetConnectionKind::VMFieldBinding && Entry.ConnectionName == TEXT("TestField");
			});
			TestNotNull(TEXT("TestField row found"), Row);
			if (!Row)
			{
				return;
			}
			TestTrue(TEXT("status is Misconfigured"), Row->Status == EWidgetConnectionStatus::Misconfigured);
			TestTrue(TEXT("fixability is Unbridgeable"), Row->Fixability == EWidgetConnectionFixability::Unbridgeable);
			TestTrue(TEXT("fix carries the allowlist caveat"), Row->Fix.Contains(TEXT("allowlist")));
		});

		It("a mismatched-type VM field binding whose only conversion functions need more inputs reports Misconfigured/Unbridgeable", [this]()
		{
			TestBP = WidgetAnalysisMVVMTest::MakeEmptyWidgetBlueprintForTest(TEXT("WBP_ConnMapperTest_"), TestCounter);
			UWidgetConnectionMapperTestWidget* Widget = TestBP->WidgetTree->ConstructWidget<UWidgetConnectionMapperTestWidget>(UWidgetConnectionMapperTestWidget::StaticClass(), TEXT("Solo"));
			TestBP->WidgetTree->RootWidget = Widget;

			UMVVMEditorSubsystem* Subsystem = GetMVVMSubsystem();
			TestNotNull(TEXT("MVVM editor subsystem available"), Subsystem);
			if (!Subsystem)
			{
				return;
			}
			Subsystem->RequestView(TestBP);
			const FGuid ViewModelId = Subsystem->AddViewModel(TestBP, UWidgetConnectionMapperTestNameViewModel::StaticClass());

			FProperty* NameFieldProperty = UWidgetConnectionMapperTestNameViewModel::StaticClass()->FindPropertyByName(TEXT("NameField"));
			FProperty* FloatDestinationProperty = UWidgetConnectionMapperTestWidget::StaticClass()->FindPropertyByName(TEXT("FloatDestination"));
			if (!NameFieldProperty || !FloatDestinationProperty)
			{
				return;
			}
			TestTrue(TEXT("precondition: the allowlist has functions that take a Name and return a float"),
				Subsystem->GetConversionFunctions(TestBP, NameFieldProperty, FloatDestinationProperty).Num() > 0);

			FMVVMBlueprintViewBinding& Binding = Subsystem->AddBinding(TestBP);
			Binding.BindingType = EMVVMBindingMode::OneWayToDestination;
			Binding.SourcePath.SetViewModelId(ViewModelId);
			Binding.SourcePath.AppendPropertyPath(TestBP, UE::MVVM::FMVVMConstFieldVariant(NameFieldProperty));
			Binding.DestinationPath.SetWidgetName(TEXT("Solo"));
			Binding.DestinationPath.AppendPropertyPath(TestBP, UE::MVVM::FMVVMConstFieldVariant(FloatDestinationProperty));

			const FWidgetConnectionMapResult Result = UWidgetBlueprintEditorSubsystem::Get()->GetWidgetConnectionMap(TestBP);

			const FWidgetConnectionEntry* Row = Result.Connections.FindByPredicate([](const FWidgetConnectionEntry& Entry)
			{
				return Entry.Kind == EWidgetConnectionKind::VMFieldBinding && Entry.ConnectionName == TEXT("NameField");
			});
			TestNotNull(TEXT("NameField row found"), Row);
			if (!Row)
			{
				return;
			}
			TestTrue(TEXT("status is Misconfigured"), Row->Status == EWidgetConnectionStatus::Misconfigured);
			TestTrue(TEXT("fixability is Unbridgeable"), Row->Fixability == EWidgetConnectionFixability::Unbridgeable);
			TestTrue(TEXT("fix says no function converts from the source alone"), Row->Fix.Contains(TEXT("from that value alone")));
		});

		It("a type-compatible VM field binding IsBindingValid still rejects for a non-type reason reports Misconfigured/Unknown", [this]()
		{
			TestBP = WidgetAnalysisMVVMTest::MakeEmptyWidgetBlueprintForTest(TEXT("WBP_ConnMapperTest_"), TestCounter);
			UWidgetConnectionMapperTestWidget* Widget = TestBP->WidgetTree->ConstructWidget<UWidgetConnectionMapperTestWidget>(UWidgetConnectionMapperTestWidget::StaticClass(), TEXT("Solo"));
			TestBP->WidgetTree->RootWidget = Widget;

			UMVVMEditorSubsystem* Subsystem = GetMVVMSubsystem();
			TestNotNull(TEXT("MVVM editor subsystem available"), Subsystem);
			if (!Subsystem)
			{
				return;
			}
			Subsystem->RequestView(TestBP);
			const FGuid ViewModelId = Subsystem->AddViewModel(TestBP, UWidgetConnectionMapperTestViewModel::StaticClass());

			FProperty* TestFieldProperty = UWidgetConnectionMapperTestViewModel::StaticClass()->FindPropertyByName(TEXT("TestField"));
			FProperty* ReadOnlyIntDestinationProperty = UWidgetConnectionMapperTestWidget::StaticClass()->FindPropertyByName(TEXT("ReadOnlyIntDestination"));
			TestNotNull(TEXT("TestField property exists"), TestFieldProperty);
			TestNotNull(TEXT("ReadOnlyIntDestination property exists"), ReadOnlyIntDestinationProperty);
			if (!TestFieldProperty || !ReadOnlyIntDestinationProperty)
			{
				return;
			}
			TestTrue(TEXT("precondition: destination is CPF_BlueprintReadOnly"), ReadOnlyIntDestinationProperty->HasAnyPropertyFlags(CPF_BlueprintReadOnly));

			FMVVMBlueprintViewBinding& Binding = Subsystem->AddBinding(TestBP);
			Binding.BindingType = EMVVMBindingMode::OneWayToDestination;
			Binding.SourcePath.SetViewModelId(ViewModelId);
			Binding.SourcePath.AppendPropertyPath(TestBP, UE::MVVM::FMVVMConstFieldVariant(TestFieldProperty));
			Binding.DestinationPath.SetWidgetName(TEXT("Solo"));
			Binding.DestinationPath.AppendPropertyPath(TestBP, UE::MVVM::FMVVMConstFieldVariant(ReadOnlyIntDestinationProperty));

			const FWidgetConnectionMapResult Result = UWidgetBlueprintEditorSubsystem::Get()->GetWidgetConnectionMap(TestBP);

			const FWidgetConnectionEntry* Row = Result.Connections.FindByPredicate([](const FWidgetConnectionEntry& Entry)
			{
				return Entry.Kind == EWidgetConnectionKind::VMFieldBinding && Entry.ConnectionName == TEXT("TestField");
			});
			TestNotNull(TEXT("TestField row found"), Row);
			if (!Row)
			{
				return;
			}
			TestTrue(TEXT("status is Misconfigured"), Row->Status == EWidgetConnectionStatus::Misconfigured);
			TestTrue(TEXT("fixability is Unknown since IsBindingValid rejected it for a non-type reason"), Row->Fixability == EWidgetConnectionFixability::Unknown);
			TestTrue(TEXT("fix explains the rejection isn't a type mismatch"), Row->Fix.Contains(TEXT("other than a type mismatch")));
		});

		It("a VM field binding whose destination field path names a property the widget class doesn't actually have reports Misconfigured/Unbridgeable", [this]()
		{
			// AppendPropertyPath doesn't check the owning class, so a wrong-class leaf still resolves.
			TestBP = WidgetAnalysisMVVMTest::MakeEmptyWidgetBlueprintForTest(TEXT("WBP_ConnMapperTest_"), TestCounter);
			UWidgetConnectionMapperTestWidget* Widget = TestBP->WidgetTree->ConstructWidget<UWidgetConnectionMapperTestWidget>(UWidgetConnectionMapperTestWidget::StaticClass(), TEXT("Solo"));
			TestBP->WidgetTree->RootWidget = Widget;

			UMVVMEditorSubsystem* Subsystem = GetMVVMSubsystem();
			TestNotNull(TEXT("MVVM editor subsystem available"), Subsystem);
			if (!Subsystem)
			{
				return;
			}
			Subsystem->RequestView(TestBP);
			const FGuid ViewModelId = Subsystem->AddViewModel(TestBP, UWidgetConnectionMapperTestViewModel::StaticClass());

			FProperty* TestFieldProperty = UWidgetConnectionMapperTestViewModel::StaticClass()->FindPropertyByName(TEXT("TestField"));
			TestNotNull(TEXT("TestField property exists on the ViewModel"), TestFieldProperty);
			if (!TestFieldProperty)
			{
				return;
			}
			TestNull(TEXT("TestField does not exist on the widget class (precondition for this test)"),
				UWidgetConnectionMapperTestWidget::StaticClass()->FindPropertyByName(TEXT("TestField")));

			FMVVMBlueprintViewBinding& Binding = Subsystem->AddBinding(TestBP);
			Binding.BindingType = EMVVMBindingMode::OneWayToDestination;
			Binding.SourcePath.SetViewModelId(ViewModelId);
			Binding.SourcePath.AppendPropertyPath(TestBP, UE::MVVM::FMVVMConstFieldVariant(TestFieldProperty));
			Binding.DestinationPath.SetWidgetName(TEXT("Solo"));
			Binding.DestinationPath.AppendPropertyPath(TestBP, UE::MVVM::FMVVMConstFieldVariant(TestFieldProperty));

			const FWidgetConnectionMapResult Result = UWidgetBlueprintEditorSubsystem::Get()->GetWidgetConnectionMap(TestBP);

			const FWidgetConnectionEntry* Row = Result.Connections.FindByPredicate([](const FWidgetConnectionEntry& Entry)
			{
				return Entry.Kind == EWidgetConnectionKind::VMFieldBinding && Entry.ConnectionName == TEXT("TestField");
			});
			TestNotNull(TEXT("TestField row found"), Row);
			if (!Row)
			{
				return;
			}
			TestTrue(TEXT("status is Misconfigured"), Row->Status == EWidgetConnectionStatus::Misconfigured);
			TestTrue(TEXT("fixability is Unbridgeable"), Row->Fixability == EWidgetConnectionFixability::Unbridgeable);
			TestTrue(TEXT("fix names the destination field"), Row->Fix.Contains(TEXT("destination field")));
			TestTrue(TEXT("fix explains the field doesn't resolve to a live property"), Row->Fix.Contains(TEXT("does not resolve to a live property")));
		});
	});

	Describe("GetWidgetConnectionMap EventBinding rows", [this]()
	{
		It("an enabled MVVM event binding reports Connected with KindDetail=mvvm", [this]()
		{
			TestBP = WidgetAnalysisMVVMTest::MakeEmptyWidgetBlueprintForTest(TEXT("WBP_ConnMapperTest_"), TestCounter);
			UButton* Button = TestBP->WidgetTree->ConstructWidget<UButton>(UButton::StaticClass(), TEXT("Btn"));
			TestBP->WidgetTree->RootWidget = Button;

			UMVVMEditorSubsystem* Subsystem = GetMVVMSubsystem();
			TestNotNull(TEXT("MVVM editor subsystem available"), Subsystem);
			if (!Subsystem)
			{
				return;
			}
			UMVVMBlueprintView* View = Subsystem->RequestView(TestBP);
			TestNotNull(TEXT("view"), View);
			if (!View)
			{
				return;
			}
			// Bypasses AddEvent's bAllowBindingEvent project-setting gate.
			UMVVMBlueprintViewEvent* Event = View->AddDefaultEvent();
			TestNotNull(TEXT("event created"), Event);
			if (!Event)
			{
				return;
			}

			FMulticastDelegateProperty* OnClickedProperty = CastField<FMulticastDelegateProperty>(UButton::StaticClass()->FindPropertyByName(TEXT("OnClicked")));
			TestNotNull(TEXT("UButton::OnClicked exists"), OnClickedProperty);
			if (!OnClickedProperty)
			{
				return;
			}
			FMVVMBlueprintPropertyPath EventPath;
			EventPath.SetWidgetName(TEXT("Btn"));
			EventPath.AppendPropertyPath(TestBP, UE::MVVM::FMVVMConstFieldVariant(OnClickedProperty));
			Event->SetEventPath(EventPath);

			const FWidgetConnectionMapResult Result = UWidgetBlueprintEditorSubsystem::Get()->GetWidgetConnectionMap(TestBP);

			const FWidgetConnectionEntry* Row = Result.Connections.FindByPredicate([](const FWidgetConnectionEntry& Entry)
			{
				return Entry.Kind == EWidgetConnectionKind::EventBinding && Entry.ConnectionName == TEXT("OnClicked");
			});
			TestNotNull(TEXT("OnClicked event-binding row found"), Row);
			if (!Row)
			{
				return;
			}
			TestTrue(TEXT("status is Connected"), Row->Status == EWidgetConnectionStatus::Connected);
			TestEqual(TEXT("kind detail"), Row->KindDetail, FString(TEXT("mvvm")));
			TestEqual(TEXT("widget"), Row->Widget, FString(TEXT("Btn")));
		});

		It("an MVVM event binding names the ViewModel function it calls as the handler", [this]()
		{
			TestBP = WidgetAnalysisMVVMTest::MakeEmptyWidgetBlueprintForTest(TEXT("WBP_ConnMapperTest_"), TestCounter);
			UButton* Button = TestBP->WidgetTree->ConstructWidget<UButton>(UButton::StaticClass(), TEXT("Btn"));
			TestBP->WidgetTree->RootWidget = Button;
			Button->bIsVariable = true;

			UMVVMEditorSubsystem* Subsystem = GetMVVMSubsystem();
			UMVVMBlueprintView* View = Subsystem ? Subsystem->RequestView(TestBP) : nullptr;
			TestNotNull(TEXT("view"), View);
			if (!View)
			{
				return;
			}
			// Adding a ViewModel recompiles, so it comes before the event exists with its paths unset.
			const FGuid ViewModelId = Subsystem->AddViewModel(TestBP, UWidgetConnectionMapperTestViewModel::StaticClass());
			UMVVMBlueprintViewEvent* Event = View->AddDefaultEvent();
			TestNotNull(TEXT("event created"), Event);
			if (!Event)
			{
				return;
			}

			FMulticastDelegateProperty* OnClickedProperty = CastField<FMulticastDelegateProperty>(UButton::StaticClass()->FindPropertyByName(TEXT("OnClicked")));
			UFunction* HandlerFunction = UWidgetConnectionMapperTestViewModel::StaticClass()->FindFunctionByName(TEXT("HandleActionClicked"));
			TestNotNull(TEXT("UButton::OnClicked exists"), OnClickedProperty);
			TestNotNull(TEXT("ViewModel handler function exists"), HandlerFunction);
			if (!OnClickedProperty || !HandlerFunction)
			{
				return;
			}
			FMVVMBlueprintPropertyPath EventPath;
			EventPath.SetWidgetName(TEXT("Btn"));
			EventPath.AppendPropertyPath(TestBP, UE::MVVM::FMVVMConstFieldVariant(OnClickedProperty));
			Event->SetEventPath(EventPath);
			FMVVMBlueprintPropertyPath DestinationPath;
			DestinationPath.SetViewModelId(ViewModelId);
			DestinationPath.AppendPropertyPath(TestBP, UE::MVVM::FMVVMConstFieldVariant(HandlerFunction));
			Event->SetDestinationPath(DestinationPath);

			const FWidgetConnectionMapResult Result = UWidgetBlueprintEditorSubsystem::Get()->GetWidgetConnectionMap(TestBP);

			const FWidgetConnectionEntry* Row = Result.Connections.FindByPredicate([](const FWidgetConnectionEntry& Entry)
			{
				return Entry.Kind == EWidgetConnectionKind::EventBinding && Entry.KindDetail == TEXT("mvvm");
			});
			TestNotNull(TEXT("mvvm event-binding row found"), Row);
			if (!Row)
			{
				return;
			}
			const FMVVMBlueprintViewModelContext* ViewModelContext = View->FindViewModel(ViewModelId);
			TestNotNull(TEXT("ViewModel context"), ViewModelContext);
			if (ViewModelContext)
			{
				TestEqual(TEXT("handler"), Row->Handler, ViewModelContext->GetViewModelName().ToString() + TEXT(".HandleActionClicked"));
			}
		});

		It("an MVVM event binding to a widget function roots the handler at the widget", [this]()
		{
			TestBP = WidgetAnalysisMVVMTest::MakeEmptyWidgetBlueprintForTest(TEXT("WBP_ConnMapperTest_"), TestCounter);
			UButton* Button = TestBP->WidgetTree->ConstructWidget<UButton>(UButton::StaticClass(), TEXT("Btn"));
			TestBP->WidgetTree->RootWidget = Button;
			Button->bIsVariable = true;

			UMVVMEditorSubsystem* Subsystem = GetMVVMSubsystem();
			UMVVMBlueprintView* View = Subsystem ? Subsystem->RequestView(TestBP) : nullptr;
			UMVVMBlueprintViewEvent* Event = View ? View->AddDefaultEvent() : nullptr;
			FMulticastDelegateProperty* OnClickedProperty = CastField<FMulticastDelegateProperty>(UButton::StaticClass()->FindPropertyByName(TEXT("OnClicked")));
			UFunction* HandlerFunction = UWidget::StaticClass()->FindFunctionByName(TEXT("SetIsEnabled"));
			TestNotNull(TEXT("event created"), Event);
			TestNotNull(TEXT("widget function exists"), HandlerFunction);
			if (!Event || !OnClickedProperty || !HandlerFunction)
			{
				return;
			}
			FMVVMBlueprintPropertyPath EventPath;
			EventPath.SetWidgetName(TEXT("Btn"));
			EventPath.AppendPropertyPath(TestBP, UE::MVVM::FMVVMConstFieldVariant(OnClickedProperty));
			Event->SetEventPath(EventPath);
			FMVVMBlueprintPropertyPath DestinationPath;
			DestinationPath.SetWidgetName(TEXT("Btn"));
			DestinationPath.AppendPropertyPath(TestBP, UE::MVVM::FMVVMConstFieldVariant(HandlerFunction));
			Event->SetDestinationPath(DestinationPath);

			const FWidgetConnectionMapResult Result = UWidgetBlueprintEditorSubsystem::Get()->GetWidgetConnectionMap(TestBP);

			const FWidgetConnectionEntry* Row = Result.Connections.FindByPredicate([](const FWidgetConnectionEntry& Entry)
			{
				return Entry.Kind == EWidgetConnectionKind::EventBinding && Entry.KindDetail == TEXT("mvvm");
			});
			TestNotNull(TEXT("mvvm event-binding row found"), Row);
			if (Row)
			{
				TestEqual(TEXT("handler"), Row->Handler, FString(TEXT("Btn.SetIsEnabled")));
			}
		});

	});




	Describe("GetViewModelConnectionMap", [this]()
	{
		It("a ViewModel class with no discoverable referencing Widget Blueprints returns a valid, non-error empty result", [this]()
		{
			const FViewModelConnectionMapResult Result = UWidgetBlueprintEditorSubsystem::Get()->GetViewModelConnectionMap(UWidgetConnectionMapperTestViewModel::StaticClass());
			TestTrue(TEXT("Widgets empty"), Result.Widgets.IsEmpty());
			TestEqual(TEXT("AvailableWidgetCount zero"), Result.AvailableWidgetCount, 0);
			TestEqual(TEXT("AvailableConnectionCount zero"), Result.AvailableConnectionCount, 0);
		});

		It("groups per-widget with correct per-widget counts, and narrows each widget's rows to the queried ViewModel class", [this]()
		{
			// GetReferencers needs packages saved to disk and rescanned.
			UBlueprint* ViewModelBPA = MakeViewModelBlueprint(TEXT("WBP_ConnMapperTest_VM_A_"));
			UBlueprint* ViewModelBPB = MakeViewModelBlueprint(TEXT("WBP_ConnMapperTest_VM_B_"));
			TestNotNull(TEXT("ViewModelBPA created"), ViewModelBPA);
			TestNotNull(TEXT("ViewModelBPB created"), ViewModelBPB);
			if (!ViewModelBPA || !ViewModelBPB || !ViewModelBPA->GeneratedClass || !ViewModelBPB->GeneratedClass)
			{
				return;
			}

			TestBP = WidgetAnalysisMVVMTest::MakeEmptyWidgetBlueprintForTest(TEXT("WBP_ConnMapperTest_"), TestCounter);
			UWidgetConnectionMapperTestWidget* Solo = TestBP->WidgetTree->ConstructWidget<UWidgetConnectionMapperTestWidget>(UWidgetConnectionMapperTestWidget::StaticClass(), TEXT("Solo"));
			TestBP->WidgetTree->RootWidget = Solo;

			UMVVMEditorSubsystem* Subsystem = GetMVVMSubsystem();
			TestNotNull(TEXT("MVVM editor subsystem available"), Subsystem);
			if (!Subsystem)
			{
				return;
			}
			Subsystem->RequestView(TestBP);
			const FGuid ViewModelIdA = Subsystem->AddViewModel(TestBP, ViewModelBPA->GeneratedClass);
			Subsystem->AddViewModel(TestBP, ViewModelBPB->GeneratedClass);

			// VM_B left unbound so a class leak is catchable.
			FProperty* TestFieldProperty = UWidgetConnectionMapperTestViewModel::StaticClass()->FindPropertyByName(TEXT("TestField"));
			TestNotNull(TEXT("TestField property exists"), TestFieldProperty);
			if (!TestFieldProperty)
			{
				return;
			}
			FMVVMBlueprintViewBinding& Binding = Subsystem->AddBinding(TestBP);
			Binding.BindingType = EMVVMBindingMode::OneWayToDestination;
			Binding.SourcePath.SetViewModelId(ViewModelIdA);
			Binding.SourcePath.AppendPropertyPath(TestBP, UE::MVVM::FMVVMConstFieldVariant(TestFieldProperty));
			Binding.DestinationPath.SetWidgetName(TEXT("Solo"));
			// Exact int32 match; MVVM requires exact types or a conversion function.
			FProperty* IntDestinationProperty = UWidgetConnectionMapperTestWidget::StaticClass()->FindPropertyByName(TEXT("IntDestination"));
			TestNotNull(TEXT("UWidgetConnectionMapperTestWidget::IntDestination exists"), IntDestinationProperty);
			if (!IntDestinationProperty)
			{
				return;
			}
			Binding.DestinationPath.AppendPropertyPath(TestBP, UE::MVVM::FMVVMConstFieldVariant(IntDestinationProperty));

			FKismetEditorUtilities::CompileBlueprint(TestBP);
			FAssetRegistryModule::AssetCreated(TestBP);

			TArray<FString> SavedFilePaths;
			SaveTestPackage(ViewModelBPA, SavedFilePaths);
			SaveTestPackage(ViewModelBPB, SavedFilePaths);
			SaveTestPackage(TestBP, SavedFilePaths);

			TestEqual(TEXT("all three packages saved"), SavedFilePaths.Num(), 3);
			if (SavedFilePaths.Num() != 3)
			{
				return;
			}

			IAssetRegistry& AssetRegistry = *IAssetRegistry::Get();
			AssetRegistry.ScanFilesSynchronous(SavedFilePaths, /*bForceRescan=*/true);

			const FViewModelConnectionMapResult ResultA = UWidgetBlueprintEditorSubsystem::Get()->GetViewModelConnectionMap(TSubclassOf<UMVVMViewModelBase>(ViewModelBPA->GeneratedClass));
			TestEqual(TEXT("one referencing widget found for VM_A"), ResultA.AvailableWidgetCount, 1);
			if (ResultA.Widgets.Num() == 1)
			{
				const FViewModelWidgetConnections& WidgetConnectionsA = ResultA.Widgets[0];
				TestEqual(TEXT("VM_A widget has exactly its own two rows (TestField + Inventory)"), WidgetConnectionsA.Connections.Num(), 2);
				TestEqual(TEXT("VM_A ConnectedCount"), WidgetConnectionsA.ConnectedCount, 1);
				TestEqual(TEXT("VM_A UnconnectedCount"), WidgetConnectionsA.UnconnectedCount, 1);
				const FWidgetConnectionEntry* TestFieldRowA = WidgetConnectionsA.Connections.FindByPredicate([](const FWidgetConnectionEntry& Entry)
				{
					return Entry.ConnectionName == TEXT("TestField");
				});
				TestNotNull(TEXT("VM_A TestField row found"), TestFieldRowA);
				if (TestFieldRowA)
				{
					TestTrue(TEXT("VM_A TestField is Connected"), TestFieldRowA->Status == EWidgetConnectionStatus::Connected);
				}
			}

			{
				// The referencing Widget Blueprint is already loaded, so a package write must not stop it being mapped.
				UE::Automation::FScopedFakePackageSave Save;
				const FViewModelConnectionMapResult ResultDuringSave = UWidgetBlueprintEditorSubsystem::Get()->GetViewModelConnectionMap(TSubclassOf<UMVVMViewModelBase>(ViewModelBPA->GeneratedClass));
				TestEqual(TEXT("one referencing widget found for VM_A while a package is saving"), ResultDuringSave.AvailableWidgetCount, 1);
			}

			const FViewModelConnectionMapResult ResultB = UWidgetBlueprintEditorSubsystem::Get()->GetViewModelConnectionMap(TSubclassOf<UMVVMViewModelBase>(ViewModelBPB->GeneratedClass));
			TestEqual(TEXT("one referencing widget found for VM_B"), ResultB.AvailableWidgetCount, 1);
			if (ResultB.Widgets.Num() == 1)
			{
				const FViewModelWidgetConnections& WidgetConnectionsB = ResultB.Widgets[0];
				TestEqual(TEXT("VM_B widget has exactly its own two rows (TestField + Inventory), not VM_A's"), WidgetConnectionsB.Connections.Num(), 2);
				TestEqual(TEXT("VM_B ConnectedCount"), WidgetConnectionsB.ConnectedCount, 0);
				TestEqual(TEXT("VM_B UnconnectedCount"), WidgetConnectionsB.UnconnectedCount, 2);
				const FWidgetConnectionEntry* TestFieldRowB = WidgetConnectionsB.Connections.FindByPredicate([](const FWidgetConnectionEntry& Entry)
				{
					return Entry.ConnectionName == TEXT("TestField");
				});
				TestNotNull(TEXT("VM_B TestField row found"), TestFieldRowB);
				if (TestFieldRowB)
				{
					TestTrue(TEXT("VM_B TestField is Unconnected, not leaked as VM_A's Connected row"), TestFieldRowB->Status == EWidgetConnectionStatus::Unconnected);
				}
			}
		});

		It("keeps a widget's row for a ViewModel field it reads through a conversion function", [this]()
		{
			// GetReferencers needs packages saved to disk and rescanned.
			UBlueprint* ViewModelBP = MakeViewModelBlueprint(TEXT("WBP_ConnMapperTest_VM_Conv_"));
			TestNotNull(TEXT("ViewModelBP created"), ViewModelBP);
			TestNotNull(TEXT("ViewModelBP compiled"), ViewModelBP ? ViewModelBP->GeneratedClass.Get() : nullptr);
			if (!ViewModelBP || !ViewModelBP->GeneratedClass)
			{
				return;
			}

			TestBP = WidgetAnalysisMVVMTest::MakeEmptyWidgetBlueprintForTest(TEXT("WBP_ConnMapperTest_"), TestCounter);
			UWidgetConnectionMapperTestWidget* Solo = TestBP->WidgetTree->ConstructWidget<UWidgetConnectionMapperTestWidget>(UWidgetConnectionMapperTestWidget::StaticClass(), TEXT("Solo"));
			TestBP->WidgetTree->RootWidget = Solo;

			UMVVMEditorSubsystem* Subsystem = GetMVVMSubsystem();
			TestNotNull(TEXT("MVVM editor subsystem available"), Subsystem);
			if (!Subsystem)
			{
				return;
			}
			Subsystem->RequestView(TestBP);
			const FGuid ViewModelId = Subsystem->AddViewModel(TestBP, ViewModelBP->GeneratedClass);
			if (!AddConvertedTestFieldBinding(Subsystem, ViewModelId))
			{
				return;
			}

			FKismetEditorUtilities::CompileBlueprint(TestBP);
			FAssetRegistryModule::AssetCreated(TestBP);

			TArray<FString> SavedFilePaths;
			SaveTestPackage(ViewModelBP, SavedFilePaths);
			SaveTestPackage(TestBP, SavedFilePaths);
			TestEqual(TEXT("both packages saved"), SavedFilePaths.Num(), 2);
			if (SavedFilePaths.Num() != 2)
			{
				return;
			}
			IAssetRegistry::Get()->ScanFilesSynchronous(SavedFilePaths, /*bForceRescan=*/true);

			const FViewModelConnectionMapResult Result = UWidgetBlueprintEditorSubsystem::Get()->GetViewModelConnectionMap(TSubclassOf<UMVVMViewModelBase>(ViewModelBP->GeneratedClass));
			TestEqual(TEXT("one referencing widget found"), Result.AvailableWidgetCount, 1);
			if (Result.Widgets.Num() != 1)
			{
				return;
			}
			const FWidgetConnectionEntry* TestFieldRow = Result.Widgets[0].Connections.FindByPredicate([](const FWidgetConnectionEntry& Entry)
			{
				return Entry.ConnectionName == TEXT("TestField");
			});
			TestNotNull(TEXT("TestField row kept"), TestFieldRow);
			if (TestFieldRow)
			{
				TestTrue(TEXT("TestField is Connected, not reported unbound"), TestFieldRow->Status == EWidgetConnectionStatus::Connected);
				TestEqual(TEXT("widget"), TestFieldRow->Widget, FString(TEXT("Solo")));
			}
		});

		It("stress: GetViewModelConnectionMap over many referencing widgets; logs time and exported size", [this]()
		{
			UMVVMEditorSubsystem* Subsystem = GetMVVMSubsystem();
			TestNotNull(TEXT("MVVM editor subsystem available"), Subsystem);
			if (!Subsystem)
			{
				return;
			}

			UBlueprint* ViewModelBP = MakeViewModelBlueprint(TEXT("WBP_ConnMapperTest_StressVM_"));
			TestNotNull(TEXT("ViewModelBP created"), ViewModelBP);
			if (!ViewModelBP || !ViewModelBP->GeneratedClass)
			{
				return;
			}

			TArray<FString> SavedFilePaths;
			SaveTestPackage(ViewModelBP, SavedFilePaths);

			constexpr int32 NumReferencingWidgets = 100;
			for (int32 Index = 0; Index < NumReferencingWidgets; ++Index)
			{
				UWidgetBlueprint* ReferencingWidget = WidgetAnalysisMVVMTest::MakeEmptyWidgetBlueprintForTest(TEXT("WBP_ConnMapperTest_StressReferencer_"), TestCounter);
				if (!ReferencingWidget)
				{
					continue;
				}
				Subsystem->RequestView(ReferencingWidget);
				Subsystem->AddViewModel(ReferencingWidget, ViewModelBP->GeneratedClass);
				FKismetEditorUtilities::CompileBlueprint(ReferencingWidget);
				FAssetRegistryModule::AssetCreated(ReferencingWidget);
				SaveTestPackage(ReferencingWidget, SavedFilePaths);
			}
			if (SavedFilePaths.Num() != NumReferencingWidgets + 1)
			{
				AddError(TEXT("Fixture setup did not save every package"));
				return;
			}

			IAssetRegistry& AssetRegistry = *IAssetRegistry::Get();
			AssetRegistry.ScanFilesSynchronous(SavedFilePaths, /*bForceRescan=*/true);

			const double StartSeconds = FPlatformTime::Seconds();
			const FViewModelConnectionMapResult Result = UWidgetBlueprintEditorSubsystem::Get()->GetViewModelConnectionMap(TSubclassOf<UMVVMViewModelBase>(ViewModelBP->GeneratedClass));
			const double ElapsedSeconds = FPlatformTime::Seconds() - StartSeconds;

			FString Exported;
			FViewModelConnectionMapResult::StaticStruct()->ExportText(Exported, &Result, nullptr, nullptr, PPF_None, nullptr);

			AddInfo(FString::Printf(TEXT("GetViewModelConnectionMap: %d widgets, %d connections in %.3f s, exported text %d chars"),
				Result.Widgets.Num(), Result.AvailableConnectionCount, ElapsedSeconds, Exported.Len()));
			TestEqual(TEXT("AvailableWidgetCount"), Result.AvailableWidgetCount, NumReferencingWidgets);
			TestEqual(TEXT("Widgets.Num()"), Result.Widgets.Num(), NumReferencingWidgets);
		});

		It("GetViewModelConnectionMap loads and maps every referencer it finds", [this]()
		{
			UMVVMEditorSubsystem* Subsystem = GetMVVMSubsystem();
			TestNotNull(TEXT("MVVM editor subsystem available"), Subsystem);
			if (!Subsystem)
			{
				return;
			}

			UBlueprint* ViewModelBP = MakeViewModelBlueprint(TEXT("WBP_ConnMapperTest_CapVM_"));
			TestNotNull(TEXT("ViewModelBP created"), ViewModelBP);
			if (!ViewModelBP || !ViewModelBP->GeneratedClass)
			{
				return;
			}

			TArray<FString> SavedFilePaths;
			SaveTestPackage(ViewModelBP, SavedFilePaths);

			constexpr int32 NumReferencingWidgets = 5;
			for (int32 Index = 0; Index < NumReferencingWidgets; ++Index)
			{
				UWidgetBlueprint* ReferencingWidget = WidgetAnalysisMVVMTest::MakeEmptyWidgetBlueprintForTest(TEXT("WBP_ConnMapperTest_CapReferencer_"), TestCounter);
				TestNotNull(TEXT("ReferencingWidget created"), ReferencingWidget);
				if (!ReferencingWidget)
				{
					continue;
				}
				// A declared context alone creates an on-disk reference.
				Subsystem->RequestView(ReferencingWidget);
				Subsystem->AddViewModel(ReferencingWidget, ViewModelBP->GeneratedClass);
				FKismetEditorUtilities::CompileBlueprint(ReferencingWidget);
				FAssetRegistryModule::AssetCreated(ReferencingWidget);
				SaveTestPackage(ReferencingWidget, SavedFilePaths);
			}
			TestEqual(TEXT("6 total packages saved (5 widgets + 1 ViewModel)"), SavedFilePaths.Num(), NumReferencingWidgets + 1);
			if (SavedFilePaths.Num() != NumReferencingWidgets + 1)
			{
				return;
			}

			IAssetRegistry& AssetRegistry = *IAssetRegistry::Get();
			AssetRegistry.ScanFilesSynchronous(SavedFilePaths, /*bForceRescan=*/true);

			const FViewModelConnectionMapResult Result = UWidgetBlueprintEditorSubsystem::Get()->GetViewModelConnectionMap(ViewModelBP->GeneratedClass.Get());

			TestEqual(TEXT("every referencer was loaded and mapped"), Result.Widgets.Num(), NumReferencingWidgets);

			for (const FViewModelWidgetConnections& WidgetConnections : Result.Widgets)
			{
				TestFalse(TEXT("each loaded widget has a real WidgetPath"), WidgetConnections.WidgetPath.IsEmpty());
			}
		});

		It("finds a Widget Blueprint that uses a native ViewModel class, and skips widgets that only reference the class's module", [this]()
		{
			UMVVMEditorSubsystem* Subsystem = GetMVVMSubsystem();
			TestNotNull(TEXT("MVVM editor subsystem available"), Subsystem);
			if (!Subsystem)
			{
				return;
			}

			// Only UMG widgets, so the native ViewModel is this widget's one reference to the fixture module.
			TestBP = WidgetAnalysisMVVMTest::MakeEmptyWidgetBlueprintForTest(TEXT("WBP_ConnMapperTest_NativeVM_"), TestCounter);
			UWidgetBlueprint* ModuleOnlyBP = WidgetAnalysisMVVMTest::MakeEmptyWidgetBlueprintForTest(TEXT("WBP_ConnMapperTest_ModuleOnly_"), TestCounter);
			TestNotNull(TEXT("TestBP created"), TestBP);
			TestNotNull(TEXT("ModuleOnlyBP created"), ModuleOnlyBP);
			if (!TestBP || !ModuleOnlyBP)
			{
				return;
			}
			TestBP->WidgetTree->RootWidget = TestBP->WidgetTree->ConstructWidget<UTextBlock>(UTextBlock::StaticClass(), TEXT("Solo"));
			Subsystem->RequestView(TestBP);
			Subsystem->AddViewModel(TestBP, UWidgetConnectionMapperTestViewModel::StaticClass());
			FKismetEditorUtilities::CompileBlueprint(TestBP);
			FAssetRegistryModule::AssetCreated(TestBP);

			// References the fixture module through a widget class, but has no ViewModel.
			ModuleOnlyBP->WidgetTree->RootWidget = ModuleOnlyBP->WidgetTree->ConstructWidget<UWidgetConnectionMapperTestWidget>(
				UWidgetConnectionMapperTestWidget::StaticClass(), TEXT("Solo"));
			FKismetEditorUtilities::CompileBlueprint(ModuleOnlyBP);
			FAssetRegistryModule::AssetCreated(ModuleOnlyBP);

			TArray<FString> SavedFilePaths;
			SaveTestPackage(TestBP, SavedFilePaths);
			SaveTestPackage(ModuleOnlyBP, SavedFilePaths);
			TestEqual(TEXT("both packages saved"), SavedFilePaths.Num(), 2);
			if (SavedFilePaths.Num() != 2)
			{
				return;
			}
			IAssetRegistry::Get()->ScanFilesSynchronous(SavedFilePaths, /*bForceRescan=*/true);

			const FViewModelConnectionMapResult Result = UWidgetBlueprintEditorSubsystem::Get()->GetViewModelConnectionMap(UWidgetConnectionMapperTestViewModel::StaticClass());
			const FString NativeUserPath = FSoftObjectPath(TestBP).ToString();
			const FString ModuleOnlyPath = FSoftObjectPath(ModuleOnlyBP).ToString();
			const FViewModelWidgetConnections* NativeUser = Result.Widgets.FindByPredicate([&NativeUserPath](const FViewModelWidgetConnections& Widget)
			{
				return Widget.WidgetPath == NativeUserPath;
			});
			TestNotNull(TEXT("the widget that uses the native ViewModel is found"), NativeUser);
			if (NativeUser)
			{
				TestFalse(TEXT("its rows are the native ViewModel's fields"), NativeUser->Connections.IsEmpty());
			}
			TestFalse(TEXT("a widget that does not use the ViewModel is not returned"), Result.Widgets.ContainsByPredicate([&ModuleOnlyPath](const FViewModelWidgetConnections& Widget)
			{
				return Widget.WidgetPath == ModuleOnlyPath;
			}));

			{
				// Both widgets are loaded, so a package write maps the user and still drops the module-only widget.
				UE::Automation::FScopedFakePackageSave Save;
				const FViewModelConnectionMapResult ResultDuringSave = UWidgetBlueprintEditorSubsystem::Get()->GetViewModelConnectionMap(UWidgetConnectionMapperTestViewModel::StaticClass());
				TestTrue(TEXT("the widget that uses the native ViewModel is found while a package is saving"), ResultDuringSave.Widgets.ContainsByPredicate([&NativeUserPath](const FViewModelWidgetConnections& Widget)
				{
					return Widget.WidgetPath == NativeUserPath;
				}));
				TestFalse(TEXT("a widget that does not use the ViewModel is not returned while a package is saving"), ResultDuringSave.Widgets.ContainsByPredicate([&ModuleOnlyPath](const FViewModelWidgetConnections& Widget)
				{
					return Widget.WidgetPath == ModuleOnlyPath;
				}));
			}
		});

		It("returns no widgets while a package is saving when a referencing Widget Blueprint would have to load", [this]()
		{
			UMVVMEditorSubsystem* Subsystem = GetMVVMSubsystem();
			TestNotNull(TEXT("MVVM editor subsystem available"), Subsystem);
			if (!Subsystem)
			{
				return;
			}

			UBlueprint* ViewModelBP = MakeViewModelBlueprint(TEXT("WBP_ConnMapperTest_UnloadedVM_"));
			TestNotNull(TEXT("ViewModelBP created"), ViewModelBP);
			if (!ViewModelBP || !ViewModelBP->GeneratedClass)
			{
				return;
			}

			TArray<FString> SavedFilePaths;
			SaveTestPackage(ViewModelBP, SavedFilePaths);

			// One referencer stays loaded and one is unloaded, so the loaded one cannot survive the refusal whichever is mapped first.
			UWidgetBlueprint* LoadedReferencer = WidgetAnalysisMVVMTest::MakeEmptyWidgetBlueprintForTest(TEXT("WBP_ConnMapperTest_LoadedReferencer_"), TestCounter);
			UWidgetBlueprint* UnloadedReferencer = WidgetAnalysisMVVMTest::MakeEmptyWidgetBlueprintForTest(TEXT("WBP_ConnMapperTest_UnloadedReferencer_"), TestCounter);
			TestNotNull(TEXT("LoadedReferencer created"), LoadedReferencer);
			TestNotNull(TEXT("UnloadedReferencer created"), UnloadedReferencer);
			if (!LoadedReferencer || !UnloadedReferencer)
			{
				return;
			}
			for (UWidgetBlueprint* Referencer : { LoadedReferencer, UnloadedReferencer })
			{
				Subsystem->RequestView(Referencer);
				Subsystem->AddViewModel(Referencer, ViewModelBP->GeneratedClass);
				FKismetEditorUtilities::CompileBlueprint(Referencer);
				FAssetRegistryModule::AssetCreated(Referencer);
				SaveTestPackage(Referencer, SavedFilePaths);
			}
			TestEqual(TEXT("3 packages saved"), SavedFilePaths.Num(), 3);
			if (SavedFilePaths.Num() != 3)
			{
				return;
			}
			IAssetRegistry::Get()->ScanFilesSynchronous(SavedFilePaths, /*bForceRescan=*/true);

			const TWeakObjectPtr<UPackage> UnloadedPackage = UnloadedReferencer->GetPackage();
			ForEachObjectWithPackage(UnloadedPackage.Get(), [](UObject* Object)
			{
				Object->ClearFlags(RF_Standalone);
				return true;
			});
			UnloadedReferencer = nullptr;
			// The undo history references the objects AddViewModel changed. Resetting it also clears an interactive editor's undo history.
			GEditor->ResetTransaction(FText::FromString(TEXT("Unload a test referencer")));
			CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
			TestFalse(TEXT("the unloaded referencer's package was collected"), UnloadedPackage.IsValid());
			if (UnloadedPackage.IsValid())
			{
				return;
			}

			{
				UE::Automation::FScopedFakePackageSave Save;
				const FViewModelConnectionMapResult Result = UWidgetBlueprintEditorSubsystem::Get()->GetViewModelConnectionMap(ViewModelBP->GeneratedClass.Get());
				TestEqual(TEXT("no widgets are returned when a referencer would have to load"), Result.Widgets.Num(), 0);
				TestEqual(TEXT("no widgets are counted when a referencer would have to load"), Result.AvailableWidgetCount, 0);
			}

			const FViewModelConnectionMapResult ResultAfterSave = UWidgetBlueprintEditorSubsystem::Get()->GetViewModelConnectionMap(ViewModelBP->GeneratedClass.Get());
			TestEqual(TEXT("both referencers are mapped once the save ends"), ResultAfterSave.Widgets.Num(), 2);
		});

		It("returns no widgets while a referencing Widget Blueprint's own package is saving, on this thread or another", [this]()
		{
			UMVVMEditorSubsystem* Subsystem = GetMVVMSubsystem();
			TestNotNull(TEXT("MVVM editor subsystem available"), Subsystem);
			if (!Subsystem)
			{
				return;
			}

			UBlueprint* ViewModelBP = MakeViewModelBlueprint(TEXT("WBP_ConnMapperTest_SavingVM_"));
			TestNotNull(TEXT("ViewModelBP created"), ViewModelBP);
			if (!ViewModelBP || !ViewModelBP->GeneratedClass)
			{
				return;
			}

			TArray<FString> SavedFilePaths;
			SaveTestPackage(ViewModelBP, SavedFilePaths);

			// A second referencer is mapped too, so it cannot survive the refusal whichever is mapped first.
			UWidgetBlueprint* SavingReferencer = WidgetAnalysisMVVMTest::MakeEmptyWidgetBlueprintForTest(TEXT("WBP_ConnMapperTest_SavingReferencer_"), TestCounter);
			UWidgetBlueprint* OtherReferencer = WidgetAnalysisMVVMTest::MakeEmptyWidgetBlueprintForTest(TEXT("WBP_ConnMapperTest_OtherReferencer_"), TestCounter);
			TestNotNull(TEXT("SavingReferencer created"), SavingReferencer);
			TestNotNull(TEXT("OtherReferencer created"), OtherReferencer);
			if (!SavingReferencer || !OtherReferencer)
			{
				return;
			}
			for (UWidgetBlueprint* Referencer : { SavingReferencer, OtherReferencer })
			{
				Subsystem->RequestView(Referencer);
				Subsystem->AddViewModel(Referencer, ViewModelBP->GeneratedClass);
				FKismetEditorUtilities::CompileBlueprint(Referencer);
				FAssetRegistryModule::AssetCreated(Referencer);
				SaveTestPackage(Referencer, SavedFilePaths);
			}
			TestEqual(TEXT("3 packages saved"), SavedFilePaths.Num(), 3);
			if (SavedFilePaths.Num() != 3)
			{
				return;
			}
			IAssetRegistry::Get()->ScanFilesSynchronous(SavedFilePaths, /*bForceRescan=*/true);

			UPackage* SavingPackage = SavingReferencer->GetPackage();
			{
				// A save on another thread marks the package without setting this thread's saving flag.
				SavingPackage->SetPackageFlags(PKG_IsSaving);
				ON_SCOPE_EXIT
				{
					SavingPackage->ClearPackageFlags(PKG_IsSaving);
				};
				const FViewModelConnectionMapResult Result = UWidgetBlueprintEditorSubsystem::Get()->GetViewModelConnectionMap(ViewModelBP->GeneratedClass.Get());
				TestEqual(TEXT("no widgets are returned while another thread saves a referencer's package"), Result.Widgets.Num(), 0);
			}
			{
				UE::Automation::FScopedFakePackageSave Save(SavingPackage);
				const FViewModelConnectionMapResult Result = UWidgetBlueprintEditorSubsystem::Get()->GetViewModelConnectionMap(ViewModelBP->GeneratedClass.Get());
				TestEqual(TEXT("no widgets are returned while this thread saves a referencer's package"), Result.Widgets.Num(), 0);
			}

			const FViewModelConnectionMapResult ResultAfterSave = UWidgetBlueprintEditorSubsystem::Get()->GetViewModelConnectionMap(ViewModelBP->GeneratedClass.Get());
			TestEqual(TEXT("both referencers are mapped once the save ends"), ResultAfterSave.Widgets.Num(), 2);
		});

		It("returns no widgets while the package of a referencing Widget Blueprint's ancestor is saving", [this]()
		{
			UMVVMEditorSubsystem* Subsystem = GetMVVMSubsystem();
			TestNotNull(TEXT("MVVM editor subsystem available"), Subsystem);
			if (!Subsystem)
			{
				return;
			}

			UBlueprint* ViewModelBP = MakeViewModelBlueprint(TEXT("WBP_ConnMapperTest_SavingAncestorVM_"));
			TestNotNull(TEXT("ViewModelBP created"), ViewModelBP);
			if (!ViewModelBP || !ViewModelBP->GeneratedClass)
			{
				return;
			}

			TArray<FString> SavedFilePaths;
			SaveTestPackage(ViewModelBP, SavedFilePaths);

			// The referencer inherits from a parent that does not reference the ViewModel, so only the parent's package saves.
			UWidgetBlueprint* ParentBP = WidgetAnalysisMVVMTest::MakeEmptyWidgetBlueprintForTest(TEXT("WBP_ConnMapperTest_SavingAncestor_"), TestCounter);
			TestNotNull(TEXT("ParentBP created"), ParentBP);
			if (!ParentBP)
			{
				return;
			}
			FKismetEditorUtilities::CompileBlueprint(ParentBP);
			SaveTestPackage(ParentBP, SavedFilePaths);
			if (!ParentBP->GeneratedClass)
			{
				AddError(TEXT("ParentBP has no generated class"));
				return;
			}

			const FString ReferencerName = FString::Printf(TEXT("WBP_ConnMapperTest_ChildReferencer_%d"), TestCounter++);
			UWidgetBlueprint* ChildReferencer = UWidgetBlueprintEditorSubsystem::CreateWidgetBlueprint(
				CreatePackage(*(WidgetAnalysisMVVMTest::TestMountPoint / ReferencerName)), FName(*ReferencerName), BPTYPE_Normal,
				TSubclassOf<UUserWidget>(ParentBP->GeneratedClass.Get()), nullptr, NAME_None, /*bRegisterAndCompile=*/false);
			TestNotNull(TEXT("ChildReferencer created"), ChildReferencer);
			if (!ChildReferencer)
			{
				return;
			}
			Subsystem->RequestView(ChildReferencer);
			Subsystem->AddViewModel(ChildReferencer, ViewModelBP->GeneratedClass);
			FKismetEditorUtilities::CompileBlueprint(ChildReferencer);
			FAssetRegistryModule::AssetCreated(ChildReferencer);
			SaveTestPackage(ChildReferencer, SavedFilePaths);
			TestEqual(TEXT("3 packages saved"), SavedFilePaths.Num(), 3);
			if (SavedFilePaths.Num() != 3)
			{
				return;
			}
			IAssetRegistry::Get()->ScanFilesSynchronous(SavedFilePaths, /*bForceRescan=*/true);

			{
				// Control: saving another package maps the referencer, so only the parent's saving flag differs below.
				UE::Automation::FScopedFakePackageSave Save;
				const FViewModelConnectionMapResult Result = UWidgetBlueprintEditorSubsystem::Get()->GetViewModelConnectionMap(ViewModelBP->GeneratedClass.Get());
				TestEqual(TEXT("the referencer is mapped while an unrelated package is saving"), Result.Widgets.Num(), 1);
			}
			{
				UE::Automation::FScopedFakePackageSave Save(ParentBP->GetPackage());
				const FViewModelConnectionMapResult Result = UWidgetBlueprintEditorSubsystem::Get()->GetViewModelConnectionMap(ViewModelBP->GeneratedClass.Get());
				TestEqual(TEXT("no widgets are returned while the referencer's parent package is saving"), Result.Widgets.Num(), 0);
			}
		});
	});
}

#endif // WITH_DEV_AUTOMATION_TESTS
