// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// One expression can declare several parameters of any type. A function instance finds each of its values by the parameter's GUID.

#if WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR

#include "MaterialExpressionCookTestTypes.h"
#include "Materials/MaterialFunction.h"
#include "Materials/MaterialFunctionBuildData.h"
#include "Materials/MaterialFunctionInstance.h"
#include "Materials/MaterialFunctionInstanceBuildData.h"
#include "TestHarness.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"

namespace UE::Cook::Tests::MaterialFunctionInstanceParameter
{

TEST_CASE("RenderCooker::A function instance follows renames of the parameters an expression declares", "[RenderCooker][Materials]")
{
	TStrongObjectPtr<UMaterialFunction> Function(NewObject<UMaterialFunction>(GetTransientPackage(), NAME_None, RF_Transient));
	UMaterialExpressionCookTestAnalysisProbe* Expression = NewObject<UMaterialExpressionCookTestAnalysisProbe>(Function.Get());
	Expression->Function = Function.Get();
	Function->GetPartial<FMaterialFunctionBuildData>().GetExpressionCollection().AddExpression(Expression);

	TStrongObjectPtr<UMaterialFunctionInstance> Instance(NewObject<UMaterialFunctionInstance>(GetTransientPackage(), NAME_None, RF_Transient));
	Instance->SetParent(Function.Get());

	// Visits the values of the instance with their type
	auto ForEachType = [&Instance](auto Visit)
	{
		Visit(EMaterialParameterType::Scalar, Instance->ScalarParameterValues);
		Visit(EMaterialParameterType::Vector, Instance->VectorParameterValues);
		Visit(EMaterialParameterType::DoubleVector, Instance->DoubleVectorParameterValues);
		Visit(EMaterialParameterType::Texture, Instance->TextureParameterValues);
		Visit(EMaterialParameterType::TextureCollection, Instance->TextureCollectionParameterValues);
		Visit(EMaterialParameterType::ParameterCollection, Instance->ParameterCollectionParameterValues);
		Visit(EMaterialParameterType::Font, Instance->FontParameterValues);
		Visit(EMaterialParameterType::RuntimeVirtualTexture, Instance->RuntimeVirtualTextureParameterValues);
		Visit(EMaterialParameterType::SparseVolumeTexture, Instance->SparseVolumeTextureParameterValues);
		Visit(EMaterialParameterType::ToonProfile, Instance->ToonProfileParameterValues);
		Visit(EMaterialParameterType::MaterialCacheField, Instance->MaterialCacheFieldParameterValues);
		Visit(EMaterialParameterType::StaticSwitch, Instance->StaticSwitchParameterValues);
		Visit(EMaterialParameterType::StaticComponentMask, Instance->StaticComponentMaskParameterValues);
	};

	auto NewName = [](EMaterialParameterType Type) { return FName(TEXT("New"), static_cast<int32>(Type) + 1); };
	ForEachType([Expression, &NewName](EMaterialParameterType Type, auto& Values)
		{
			const FGuid Guid(1, 2, 3, static_cast<uint32>(Type));
			Values.AddDefaulted(2);
			Values[0].ParameterInfo.Name = TEXT("Old");
			Values[0].ExpressionGUID = Guid;
			Values[1].ParameterInfo.Name = TEXT("Other");
			Values[1].ExpressionGUID = FGuid(5, 6, 7, 8);

			FMaterialParameterMetadata Meta;
			Meta.Value.Type = Type;
			Meta.ExpressionGuid = Guid;
			Expression->InnerParameters.Emplace(NewName(Type), Meta);
		});

	Instance->GetPartial<FMaterialFunctionInstanceBuildData>().UpdateParameterSet();

	ForEachType([&NewName](EMaterialParameterType Type, auto& Values)
		{
			CAPTURE(static_cast<int32>(Type));
			CHECK(Values[0].ParameterInfo.Name == NewName(Type));
			CHECK(Values[1].ParameterInfo.Name == FName(TEXT("Other")));
		});
}

} // namespace UE::Cook::Tests::MaterialFunctionInstanceParameter

#endif // WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR
