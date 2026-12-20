// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Cooker/CookDependency.h"
#include "Cooker/CookEvents.h"
#include "Curves/CurveAtlasEditorData.h"
#include "Curves/CurveLinearColor.h"
#include "Curves/CurveLinearColorAtlas.h"
#include "HAL/FileManager.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "Materials/Material.h"
#include "Materials/MaterialBuildData.h"
#include "Materials/MaterialExpressionScalarParameter.h"
#include "Materials/MaterialInstance.h"
#include "Materials/MaterialInstanceConstant.h"
#include "Materials/MaterialInstanceSupport.h"
#include "Materials/MaterialInstanceUpdateParameterSet.h"
#include "Misc/AutomationTest.h"
#include "Misc/CoreMisc.h"
#include "Misc/PackageName.h"
#include "Misc/ScopeExit.h"
#include "UObject/Linker.h"
#include "UObject/ObjectSaveContext.h"
#include "UObject/Package.h"
#include "UObject/SavePackage.h"
#include "UObject/UObjectHash.h"

// A null entry in a material's expressions is an expression whose class is missing. The traversal must skip it, as
// GatherParameterGuidsByName does, or the two disagree about which expression a name matches.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialParameterFullTraversalSkipsMissingClassExpressionTest,
	"System.Engine.Materials.ParameterLookup.FullTraversalSkipsMissingClassExpression",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialParameterFullTraversalSkipsMissingClassExpressionTest::RunTest(const FString& Parameters)
{
	using namespace MaterialInstance_Private;

	UMaterial* Material = NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient);
	Material->GetPartial<FMaterialBuildData>().GetExpressionCollection().Expressions.Add(nullptr);
	UMaterialExpressionScalarParameter* Expression = NewObject<UMaterialExpressionScalarParameter>(Material, NAME_None, RF_Transient);
	Expression->ParameterName = FName("AfterMissingClass");
	Expression->ExpressionGUID = FGuid::NewGuid();
	Material->GetPartial<FMaterialBuildData>().GetExpressionCollection().AddExpression(Expression);
	TConstArrayView<TObjectPtr<UMaterialExpression>> Expressions = Material->GetPartial<FMaterialBuildData>().GetExpressions();
	UTEST_TRUE(TEXT("The missing-class entry precedes the parameter"), Expressions.Num() == 2 && !Expressions[0] && Expressions[1] == Expression);

	FScalarParameterValue Parameter;
	Parameter.ParameterInfo.Name = FName("AfterMissingClass");
	const bool bFound = UpdateParameter_FullTraversal<FScalarParameterValue, UMaterialExpressionScalarParameter>(Parameter, Material);
	UTEST_TRUE(TEXT("The parameter after the missing-class entry is found"), bFound);
	UTEST_TRUE(TEXT("The found parameter is the expression after the missing-class entry"), Parameter.ExpressionGUID == Expression->ExpressionGUID);
	return true;
}

// PostLoad's atlas-position value must not depend on whether something else loaded the atlas first. The atlas is saved
// to disk and its in-memory package renamed away, so it is loadable but not resident.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialParameterCurveAtlasPositionIndependentOfAtlasLoadStateTest,
	"System.Engine.Materials.ParameterLookup.CurveAtlasPositionIndependentOfAtlasLoadState",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialParameterCurveAtlasPositionIndependentOfAtlasLoadStateTest::RunTest(const FString& Parameters)
{
	using namespace MaterialInstance_Private;

	const FString PackageName = FString::Printf(TEXT("/Temp/ParameterLookup/CurveAtlas_%s"), *FGuid::NewGuid().ToString());
	const FString Filename = FPackageName::LongPackageNameToFilename(PackageName, FPackageName::GetAssetPackageExtension());

	UPackage* Package = CreatePackage(*PackageName);
	UCurveLinearColor* FirstCurve = NewObject<UCurveLinearColor>(Package, TEXT("FirstCurve"), RF_Public | RF_Standalone);
	UCurveLinearColor* SecondCurve = NewObject<UCurveLinearColor>(Package, TEXT("SecondCurve"), RF_Public | RF_Standalone);
	UCurveLinearColorAtlas* Atlas = NewObject<UCurveLinearColorAtlas>(Package, TEXT("Atlas"), RF_Public | RF_Standalone);
	Atlas->GetPartial<FCurveAtlasEditorData>().TextureSize = 2;
	Atlas->GetGradientCurves() = { FirstCurve, SecondCurve };
	Atlas->GetPartial<FCurveAtlasEditorData>().UpdateTextures();

	const auto ReleasePackage = [](UPackage* PackageToRelease)
	{
		ForEachObjectWithPackage(PackageToRelease, [](UObject* Object)
			{
				Object->ClearFlags(RF_Public | RF_Standalone);
				return true;
			});
	};
	ON_SCOPE_EXIT
	{
		if (UPackage* LoadedPackage = FindPackage(nullptr, *PackageName))
		{
			ResetLoaders(LoadedPackage);
			ReleasePackage(LoadedPackage);
		}
		IFileManager::Get().Delete(*Filename, false, false, true);
	};

	FSavePackageArgs SaveArgs;
	SaveArgs.TopLevelFlags = RF_Standalone;
	SaveArgs.SaveFlags = SAVE_NoError;
	const bool bSaved = UPackage::SavePackage(Package, nullptr, *Filename, SaveArgs);
	Package->Rename(*MakeUniqueObjectName(nullptr, UPackage::StaticClass(), FName(*(PackageName + TEXT("_Unloaded")))).ToString(), nullptr,
		REN_DontCreateRedirectors | REN_NonTransactional | REN_DoNotDirty);
	ReleasePackage(Package);
	UTEST_TRUE(TEXT("The atlas package is saved"), bSaved);

	const FString AtlasPath = PackageName + TEXT(".Atlas");
	UTEST_NULL(TEXT("The atlas is not resident before PostLoad's recalculation"), FindObject<UCurveLinearColorAtlas>(nullptr, *AtlasPath));

	TArray<FScalarParameterValue> ScalarParameterValues;
	FScalarParameterValue& Parameter = ScalarParameterValues.AddDefaulted_GetRef();
	Parameter.ParameterValue = 0.0f;
	Parameter.AtlasData.bIsUsedAsAtlasPosition = true;
	Parameter.AtlasData.Atlas = TSoftObjectPtr<UObject>(FSoftObjectPath(AtlasPath));
	Parameter.AtlasData.Curve = TSoftObjectPtr<UObject>(FSoftObjectPath(PackageName + TEXT(".SecondCurve")));
	UE::MaterialInstance::UpdateAtlasPositionScalars(ScalarParameterValues);

	UTEST_EQUAL(TEXT("The atlas position is the curve's row in the atlas on disk"), ScalarParameterValues[0].ParameterValue, 1.0f);
	return true;
}

// PostLoad reads the atlas and the curve of an atlas-position scalar untracked, so OnCookEvent must declare both packages.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialParameterAtlasPositionDeclaresAtlasAndCurveTest,
	"System.Engine.Materials.ParameterLookup.AtlasPositionDeclaresAtlasAndCurve",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialParameterAtlasPositionDeclaresAtlasAndCurveTest::RunTest(const FString& Parameters)
{
	ITargetPlatformManagerModule* TargetPlatformManager = GetTargetPlatformManager();
	const ITargetPlatform* TargetPlatform = TargetPlatformManager ? TargetPlatformManager->GetRunningTargetPlatform() : nullptr;
	UTEST_NOT_NULL(TEXT("The running target platform"), TargetPlatform);

	const FName AtlasPackageName("/Temp/ParameterLookup/DeclaredAtlas");
	const FName CurvePackageName("/Temp/ParameterLookup/DeclaredCurve");
	UPackage* Package = CreatePackage(*FString::Printf(TEXT("/Temp/ParameterLookup/Instance_%s"), *FGuid::NewGuid().ToString()));
	UMaterialInstanceConstant* Instance = NewObject<UMaterialInstanceConstant>(Package, NAME_None, RF_Transient);
	FScalarParameterValue& Parameter = Instance->ScalarParameterValues.AddDefaulted_GetRef();
	Parameter.AtlasData.bIsUsedAsAtlasPosition = true;
	Parameter.AtlasData.Atlas = TSoftObjectPtr<UObject>(FSoftObjectPath(AtlasPackageName.ToString() + TEXT(".Atlas")));
	Parameter.AtlasData.Curve = TSoftObjectPtr<UObject>(FSoftObjectPath(CurvePackageName.ToString() + TEXT(".Curve")));

	FObjectSaveContextData SaveContextData;
	SaveContextData.TargetPlatform = TargetPlatform;
	UE::Cook::FCookEventContext CookContext(SaveContextData);
	Instance->OnCookEvent(UE::Cook::ECookEvent::PlatformCookDependencies, CookContext);

	const TArray<UE::Cook::FCookDependency>* LoadDependencies = SaveContextData.BuildResultDependencies.Find(UE::Cook::BuildResult::NAME_Load);
	UTEST_NOT_NULL(TEXT("OnCookEvent declares load dependencies"), LoadDependencies);
	TestTrue(TEXT("The atlas package is declared"), LoadDependencies->Contains(UE::Cook::FCookDependency::Package(AtlasPackageName)));
	TestTrue(TEXT("The curve package is declared"), LoadDependencies->Contains(UE::Cook::FCookDependency::Package(CurvePackageName)));
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
