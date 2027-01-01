// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// A material, a function with expressions, a comment and material inputs, and instances of the function, saved to a package and
// loaded back in a process without Engine. Saving a material needs the cook host this module registers.

#if WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR

#include "Curves/CurveLinearColor.h"
#include "Curves/CurveLinearColorAtlas.h"
#include "Engine/Font.h"
#include "Engine/TextureCollection.h"
#include "Engine/ToonProfile.h"
#include "HAL/CriticalSection.h"
#include "HAL/FileManager.h"
#include "Materials/Material.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialExpressionCollection.h"
#include "Materials/MaterialExpressionComment.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionConstant3Vector.h"
#include "Materials/MaterialExpressionMultiply.h"
#include "Materials/MaterialFunction.h"
#include "Materials/MaterialFunctionEditorOnlyData.h"
#include "Materials/MaterialFunctionInstance.h"
#include "Materials/MaterialFunctionInstanceBuildData.h"
#include "Misc/OutputDevice.h"
#include "Misc/OutputDeviceRedirector.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Misc/ScopeLock.h"
#include "TestHarness.h"
#include "UObject/GarbageCollection.h"
#include "UObject/Package.h"
#include "UObject/SavePackage.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UObjectHash.h"
#include "UObject/WeakObjectPtrTemplates.h"
#include "VT/RuntimeVirtualTexture.h"

namespace UE::Cook::Tests::MaterialExpressionSaveLoad
{

template <typename ExpressionType>
static ExpressionType* AddExpression(UObject& Owner, FMaterialExpressionCollection& Collection, const TCHAR* Name)
{
	ExpressionType* Expression = NewObject<ExpressionType>(&Owner, Name);
	Collection.AddExpression(Expression);
	return Expression;
}

static void ReleasePackage(UPackage& Package)
{
	ForEachObjectWithPackage(&Package, [](UObject* Object)
		{
			Object->ClearFlags(RF_Public | RF_Standalone);
			return true;
		});
}

// Collects the warnings about a missing StateId logged while it lives.
class FMissingStateIdWarnings final : public FOutputDevice
{
public:
	FMissingStateIdWarnings()
	{
		// Lines queued before it lives belong to earlier work.
		GLog->FlushThreadedLogs();
		GLog->AddOutputDevice(this);
	}

	virtual ~FMissingStateIdWarnings() override
	{
		GLog->RemoveOutputDevice(this);
	}

	virtual void Serialize(const TCHAR* Text, ELogVerbosity::Type Verbosity, const FName& Category) override
	{
		const FStringView Line(Text);
		if (Line.Contains(TEXTVIEW("was saved without a valid StateId")))
		{
			FScopeLock Lock(&Mutex);
			Lines.Emplace(Line);
		}
	}

	virtual bool CanBeUsedOnAnyThread() const override
	{
		return true;
	}

	TArray<FString> Get() const
	{
		GLog->FlushThreadedLogs();
		FScopeLock Lock(&Mutex);
		return Lines;
	}

private:
	mutable FCriticalSection Mutex;
	TArray<FString> Lines;
};

TEST_CASE("RenderCooker::A material and a function keep their expressions through save and load", "[RenderCooker][Materials]")
{
	const FString RootDir = FPaths::ProjectIntermediateDir() / TEXT("MaterialExpressionSaveLoadTests") / FGuid::NewGuid().ToString();
	const FString ContentDir = RootDir / TEXT("Content/");
	const TCHAR* MountPoint = TEXT("/MaterialExpressionSaveLoadTests/");
	FPackageName::RegisterMountPoint(MountPoint, ContentDir);
	ON_SCOPE_EXIT
	{
		FPackageName::UnRegisterMountPoint(MountPoint, ContentDir);
		IFileManager::Get().DeleteDirectory(*RootDir, false, true);
	};

	const FString PackageName = TEXT("/MaterialExpressionSaveLoadTests/Graph");
	UPackage* Package = CreatePackage(*PackageName);
	UMaterial* Material = NewObject<UMaterial>(Package, TEXT("Material"), RF_Public | RF_Standalone);
	UMaterialFunction* Function = NewObject<UMaterialFunction>(Package, TEXT("Function"), RF_Public | RF_Standalone);

	// The expressions leave Material and Function unset: UMaterialExpression::PostLoad sets them from the outer.
	FMaterialExpressionCollection& MaterialExpressions = Material->GetEditorOnlyData()->ExpressionCollection;
	UMaterialExpressionConstant3Vector* Vector = AddExpression<UMaterialExpressionConstant3Vector>(*Material, MaterialExpressions, TEXT("Vector"));
	Vector->Constant = FLinearColor(0.1f, 0.2f, 0.3f);
	UMaterialExpressionMultiply* Multiply = AddExpression<UMaterialExpressionMultiply>(*Material, MaterialExpressions, TEXT("Multiply"));
	Multiply->A.Connect(1, Vector);
	Multiply->ConstB = 2.0f;
	UMaterialExpressionComment* Comment = NewObject<UMaterialExpressionComment>(Material, TEXT("Comment"));
	Comment->Text = TEXT("Tint");
	Comment->SizeX = 320;
	MaterialExpressions.AddComment(Comment);
	UMaterialEditorOnlyData* MaterialData = Material->GetEditorOnlyData();
	MaterialData->BaseColor.Connect(3, Vector);
	MaterialData->Roughness.UseConstant = true;
	MaterialData->Roughness.Constant = 0.625f;
	MaterialData->EmissiveColor.UseConstant = true;
	MaterialData->EmissiveColor.Constant = FLinearColor(0.2f, 0.4f, 0.6f, 1.0f);

	FMaterialExpressionCollection& FunctionExpressions = Function->GetEditorOnlyData()->ExpressionCollection;
	UMaterialExpressionConstant* FunctionConstant = AddExpression<UMaterialExpressionConstant>(*Function, FunctionExpressions, TEXT("FunctionConstant"));
	FunctionConstant->R = 0.75f;

	// Two instances below a final one: the switch override of the first is already blocked when it is saved, of the second it isn't.
	UMaterialFunctionInstance* FinalInstance = NewObject<UMaterialFunctionInstance>(Package, TEXT("FinalInstance"), RF_Public | RF_Standalone);
	FinalInstance->SetParent(Function);
	FinalInstance->bFinal = true;
	const FGuid InstanceStateId = FinalInstance->StateId;
	// Loading an instance finishes loading the objects its values name.
	FinalInstance->ScalarParameterValues.AddDefaulted_GetRef().AtlasData.Curve = NewObject<UCurveLinearColor>(Package, TEXT("Curve"), RF_Public | RF_Standalone);
	FinalInstance->TextureCollectionParameterValues.AddDefaulted_GetRef().ParameterValue = NewObject<UTextureCollection>(Package, TEXT("Collection"), RF_Public | RF_Standalone);
	FinalInstance->FontParameterValues.AddDefaulted_GetRef().FontValue = NewObject<UFont>(Package, TEXT("Font"), RF_Public | RF_Standalone);
	FinalInstance->RuntimeVirtualTextureParameterValues.AddDefaulted_GetRef().ParameterValue = NewObject<URuntimeVirtualTexture>(Package, TEXT("VirtualTexture"), RF_Public | RF_Standalone);
	FinalInstance->ToonProfileParameterValues.AddDefaulted_GetRef().ParameterValue = NewObject<UToonProfile>(Package, TEXT("Profile"), RF_Public | RF_Standalone);
	for (const TCHAR* Name : { TEXT("Blocked"), TEXT("NotBlocked") })
	{
		UMaterialFunctionInstance* Child = NewObject<UMaterialFunctionInstance>(Package, Name, RF_Public | RF_Standalone);
		Child->SetParent(FinalInstance);
		Child->StaticSwitchParameterValues.Emplace(FMaterialParameterInfo(TEXT("Switch")), true, true, FGuid(1, 2, 3, 4));
		// An instance saved without a StateId gets one when it loads.
		Child->StateId.Invalidate();
	}
	CHECK(FindObject<UMaterialFunctionInstance>(Package, TEXT("Blocked"))->GetPartial<FMaterialFunctionInstanceBuildData>().EnforceFinal());

	const FString Filename = FPackageName::LongPackageNameToFilename(PackageName, FPackageName::GetAssetPackageExtension());
	FSavePackageArgs SaveArgs;
	SaveArgs.TopLevelFlags = RF_Standalone;
	REQUIRE(UPackage::SavePackage(Package, nullptr, *Filename, SaveArgs));

	// The load below has to come from the file.
	const TWeakObjectPtr<UMaterial> Saved = Material;
	ReleasePackage(*Package);
	Package->MarkAsGarbage();
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	REQUIRE(!Saved.IsValid());

	const FMissingStateIdWarnings MissingStateIdWarnings;
	UMaterial* LoadedMaterial = LoadObject<UMaterial>(nullptr, *(PackageName + TEXT(".Material")));
	REQUIRE(LoadedMaterial);
	// Runs before the mount point and folder go away, so a rerun in this process starts without the package.
	ON_SCOPE_EXIT
	{
		UPackage* LoadedPackage = LoadedMaterial->GetPackage();
		ReleasePackage(*LoadedPackage);
		LoadedPackage->MarkAsGarbage();
		CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	};
	UMaterialFunction* LoadedFunction = FindObject<UMaterialFunction>(LoadedMaterial->GetPackage(), TEXT("Function"));
	REQUIRE(LoadedFunction);

	const FMaterialExpressionCollection& LoadedExpressions = LoadedMaterial->GetEditorOnlyData()->ExpressionCollection;
	REQUIRE(LoadedExpressions.Expressions.Num() == 2);
	UMaterialExpressionConstant3Vector* LoadedVector = Cast<UMaterialExpressionConstant3Vector>(LoadedExpressions.Expressions[0]);
	UMaterialExpressionMultiply* LoadedMultiply = Cast<UMaterialExpressionMultiply>(LoadedExpressions.Expressions[1]);
	REQUIRE(LoadedVector);
	REQUIRE(LoadedMultiply);
	CHECK(LoadedVector->Constant == FLinearColor(0.1f, 0.2f, 0.3f));
	CHECK(LoadedVector->Material == LoadedMaterial);
	CHECK(LoadedMultiply->Material == LoadedMaterial);
	CHECK(LoadedMultiply->ConstB == 2.0f);

	// Connections keep their expression, output and mask.
	CHECK(LoadedMultiply->A.Expression == LoadedVector);
	CHECK(LoadedMultiply->A.OutputIndex == 1);
	CHECK(LoadedMultiply->A.Mask == 1);
	CHECK(LoadedMultiply->A.MaskR == 1);
	CHECK(LoadedMultiply->A.MaskG == 0);
	CHECK(LoadedMultiply->A.MaskB == 0);
	CHECK(LoadedMultiply->A.MaskA == 0);
	CHECK(LoadedMultiply->A.GetConnectedOutputIndex() == 1);
	const UMaterialEditorOnlyData* LoadedData = LoadedMaterial->GetEditorOnlyData();
	CHECK(LoadedData->BaseColor.Expression == LoadedVector);
	CHECK(LoadedData->BaseColor.OutputIndex == 3);
	CHECK(LoadedData->BaseColor.Mask == 1);
	CHECK(LoadedData->BaseColor.MaskR == 0);
	CHECK(LoadedData->BaseColor.MaskG == 0);
	CHECK(LoadedData->BaseColor.MaskB == 1);
	CHECK(LoadedData->BaseColor.MaskA == 0);
	CHECK(LoadedData->BaseColor.GetConnectedOutputIndex() == 3);
	CHECK(LoadedData->Roughness.UseConstant);
	CHECK(LoadedData->Roughness.Constant == 0.625f);
	CHECK(LoadedData->EmissiveColor.UseConstant);
	CHECK(LoadedData->EmissiveColor.Constant == FLinearColor(0.2f, 0.4f, 0.6f, 1.0f));
	CHECK(!LoadedData->Metallic.IsConnected());

	REQUIRE(LoadedExpressions.EditorComments.Num() == 1);
	const UMaterialExpressionComment* LoadedComment = LoadedExpressions.EditorComments[0];
	REQUIRE(LoadedComment);
	CHECK(LoadedComment->Text == TEXT("Tint"));
	CHECK(LoadedComment->SizeX == 320);
	CHECK(LoadedComment->Material == LoadedMaterial);

	const FMaterialExpressionCollection& LoadedFunctionExpressions = LoadedFunction->GetEditorOnlyData()->ExpressionCollection;
	REQUIRE(LoadedFunctionExpressions.Expressions.Num() == 1);
	const UMaterialExpressionConstant* LoadedFunctionConstant = Cast<UMaterialExpressionConstant>(LoadedFunctionExpressions.Expressions[0]);
	REQUIRE(LoadedFunctionConstant);
	CHECK(LoadedFunctionConstant->R == 0.75f);
	CHECK(LoadedFunctionConstant->Function == LoadedFunction);
	CHECK(LoadedFunctionConstant->Material == nullptr);

	UMaterialFunctionInstance* LoadedFinal = FindObject<UMaterialFunctionInstance>(LoadedMaterial->GetPackage(), TEXT("FinalInstance"));
	REQUIRE(LoadedFinal);
	CHECK(LoadedFinal->Parent == LoadedFunction);
	CHECK(LoadedFinal->Base == LoadedFunction);
	CHECK(LoadedFinal->bFinal);
	CHECK(LoadedFinal->StateId == InstanceStateId);
	REQUIRE(LoadedFinal->ScalarParameterValues.Num() == 1);
	REQUIRE(LoadedFinal->TextureCollectionParameterValues.Num() == 1);
	REQUIRE(LoadedFinal->FontParameterValues.Num() == 1);
	REQUIRE(LoadedFinal->RuntimeVirtualTextureParameterValues.Num() == 1);
	REQUIRE(LoadedFinal->ToonProfileParameterValues.Num() == 1);
	const UObject* const LoadedValues[] =
	{
		LoadedFinal->ScalarParameterValues[0].AtlasData.Curve.Get(),
		LoadedFinal->TextureCollectionParameterValues[0].ParameterValue,
		LoadedFinal->FontParameterValues[0].FontValue,
		LoadedFinal->RuntimeVirtualTextureParameterValues[0].ParameterValue,
		LoadedFinal->ToonProfileParameterValues[0].ParameterValue,
	};
	for (const UObject* LoadedValue : LoadedValues)
	{
		REQUIRE(LoadedValue);
		CHECK_FALSE(LoadedValue->HasAnyFlags(RF_NeedPostLoad));
	}
	// Only the two instances saved without a StateId are reported.
	CHECK(MissingStateIdWarnings.Get().Num() == 2);
	for (const TCHAR* Name : { TEXT("Blocked"), TEXT("NotBlocked") })
	{
		UMaterialFunctionInstance* LoadedChild = FindObject<UMaterialFunctionInstance>(LoadedMaterial->GetPackage(), Name);
		REQUIRE(LoadedChild);
		CHECK(LoadedChild->Parent == LoadedFinal);
		CHECK(LoadedChild->StateId.IsValid());

		// Loading blocks the override that was saved with the instance and keeps the one that was already blocked.
		FMaterialFunctionInstanceBuildData& LoadedChildData = LoadedChild->GetPartial<FMaterialFunctionInstanceBuildData>();
		CHECK(LoadedChild->StaticSwitchParameterValues.IsEmpty());
		CHECK(LoadedChildData.IsStaticParameterStashedForFinal(TEXT("Switch")));
		LoadedFinal->bFinal = false;
		CHECK(LoadedChildData.EnforceFinal());
		LoadedFinal->bFinal = true;
		REQUIRE(LoadedChild->StaticSwitchParameterValues.Num() == 1);
		CHECK(LoadedChild->StaticSwitchParameterValues[0].Value);
		CHECK(LoadedChild->StaticSwitchParameterValues[0].bOverride);
	}
}

} // namespace UE::Cook::Tests::MaterialExpressionSaveLoad

#endif // WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR
