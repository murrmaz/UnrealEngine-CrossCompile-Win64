// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/MaterialExpressionDynamicLayers.h"

#if WITH_EDITOR
#include "Materials/IMaterialBuildEngineHost.h"
#include "Materials/IMaterialBuildHost.h"
#include "Materials/MaterialAggregate.h"
#include "Materials/MaterialAttributesAggregate.h"
#include "Materials/MaterialLayerSignature.h"
#include "Materials/MaterialLayerSlotTable.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialLayerTranslation.h"
#include "MIR/MIREmitter.h"
#endif // WITH_EDITOR

#include UE_INLINE_GENERATED_CPP_BY_NAME(MaterialExpressionDynamicLayers)

#define LOCTEXT_NAMESPACE "MaterialExpression"

#if WITH_EDITOR

UMaterialExpressionDynamicLayers::UMaterialExpressionDynamicLayers(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
#if WITH_EDITORONLY_DATA
	MenuCategories.Add(LOCTEXT("Layers", "Layers"));
#endif
}

UE::MaterialLayers::FLayerSignature UMaterialExpressionDynamicLayers::GetSignature() const
{
	// A null payload means MaterialAttributes, the signature never holds the MaterialAttributes aggregate.
	UE::MaterialLayers::FLayerSignature Signature;
	if (PayloadAggregate != MaterialAttributesAggregate::Get())
	{
		Signature.Payload = PayloadAggregate;
	}
	Signature.ReadOnly = ReadOnlyAggregate;
	return Signature;
}

void UMaterialExpressionDynamicLayers::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);

	// The type of the Input pin and of the output follows PayloadAggregate.
	const FName MemberPropertyName = PropertyChangedEvent.GetMemberPropertyName();
	if (MemberPropertyName != GET_MEMBER_NAME_CHECKED(UMaterialExpressionDynamicLayers, PayloadAggregate)
		&& MemberPropertyName != GET_MEMBER_NAME_CHECKED(UMaterialExpressionDynamicLayers, ReadOnlyAggregate))
	{
		return;
	}

	// The ReadOnly pin exists only when ReadOnlyAggregate is set, and nothing reads a connection left on it.
	if (!ReadOnlyAggregate)
	{
		ReadOnly = FExpressionInput();
	}
	UE::MaterialBuild::GetEngineHost().ReconstructExpressionGraphNode(*this);
}

void UMaterialExpressionDynamicLayers::Build(FMaterialEmitter& Em)
{
	// The stack belongs to the material: inside a material function, the pins would not read what the function is
	// called with, and a layer cannot stack layers.
	if (Em.GetSubgraphExpression() || Em.GetSubgraphFunction())
	{
		UE_MIR_ERROR(Em, TEXT("Dynamic Layers: the expression cannot be used within a material function."));
	}

	// Record the expression before checking compatibility mode or reading inputs, so the post-build palette check knows
	// the material has a Dynamic Layers expression even if this build reports an error or defers.
	if (!MaterialTranslation::RegisterDynamicLayersExpression(Em, *this))
	{
		UE_MIR_ERROR(Em, TEXT("The material has more than one Dynamic Layers expression. Only one is allowed."));
	}

	// A layer is translated on its own with the Standard profile, and its body here must read its uniforms the same way.
	if (Em.IsCompatibilityMode())
	{
		UE_MIR_ERROR(Em, TEXT("Materials with a Dynamic Layers expression require the Standard translator profile."));
	}

	MIR::FAggregate const* MIRPayloadAggregate = Em.GetMaterialAttributesAggregate();
	const bool bIsMaterialAttributesPayload = !PayloadAggregate || PayloadAggregate == MaterialAttributesAggregate::Get();
	if (!bIsMaterialAttributesPayload)
	{
		MIR::FValueRef Error;
		MIRPayloadAggregate = Em.DeclareMaterialAggregate(PayloadAggregate, Error);
		UE_MIR_CHECK(Em, Error);
	}

	MIR::FValueRef InputValue = Em.TryInput(&Input);
	UE_MIR_CHECK(Em, InputValue);
	if (InputValue)
	{
		InputValue = Em.CheckIsAggregate(InputValue, MIRPayloadAggregate);
	}
	else
	{
		InputValue = bIsMaterialAttributesPayload ? Em.DefaultMaterialAttributes() : Em.Aggregate(MIRPayloadAggregate);
	}
	UE_MIR_CHECK(Em, InputValue);

	MIR::FAggregate const* MIRReadOnlyAggregate = nullptr;
	MIR::FValueRef ReadOnlyValue;
	if (ReadOnlyAggregate)
	{
		MIR::FValueRef Error;
		MIRReadOnlyAggregate = Em.DeclareMaterialAggregate(ReadOnlyAggregate, Error);
		UE_MIR_CHECK(Em, Error);

		ReadOnlyValue = Em.TryInput(&ReadOnly);
		UE_MIR_CHECK(Em, ReadOnlyValue);
		ReadOnlyValue = ReadOnlyValue ? Em.CheckIsAggregate(ReadOnlyValue, MIRReadOnlyAggregate) : Em.Aggregate(MIRReadOnlyAggregate);
		UE_MIR_CHECK(Em, ReadOnlyValue);
	}

	const MIR::FValueRef Stacked = MaterialTranslation::EmitMaterialLayerDispatch(Em, GetSignature(), MIRPayloadAggregate, InputValue, ReadOnlyValue, MIRReadOnlyAggregate);
	UE_MIR_CHECK(Em, Stacked);
	Em.Output(0, Stacked ? Stacked : InputValue);
}

int32 UMaterialExpressionDynamicLayers::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return UE::Materials::GetMaterialBuildHost().MaterialCompiler_Error(*Compiler, TEXT("Dynamic Layers requires the new material translator."));
}

void UMaterialExpressionDynamicLayers::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Dynamic Layers"));
}

FExpressionInput* UMaterialExpressionDynamicLayers::GetInput(int32 InputIndex)
{
	switch (InputIndex)
	{
		case 0: return &Input;
		case 1: return ReadOnlyAggregate ? &ReadOnly : nullptr;
		default: return nullptr;
	}
}

FName UMaterialExpressionDynamicLayers::GetInputName(int32 InputIndex) const
{
	switch (InputIndex)
	{
		case 0: return TEXT("Input");
		case 1: return TEXT("ReadOnly");
		default: return NAME_None;
	}
}

void UMaterialExpressionDynamicLayers::GetIncludeFilePaths(TSet<FString>& OutIncludeFilePaths) const
{
	// The generated code of the material includes the layer accessors when it runs a palette. The generated code is not
	// a file the shader map id hashes, so the accessors are keyed as an include of the expression.
	OutIncludeFilePaths.Add(UE::MaterialLayers::AccessorShaderFilePath);
}

EMaterialValueType UMaterialExpressionDynamicLayers::GetInputValueType(int32 InputIndex)
{
	if (InputIndex == 0)
	{
		return GetOutputValueType(0);
	}
	return InputIndex == 1 && ReadOnlyAggregate == MaterialAttributesAggregate::Get() ? MCT_MaterialAttributes : MCT_Unknown;
}

EMaterialValueType UMaterialExpressionDynamicLayers::GetOutputValueType(int32 OutputIndex)
{
	return !PayloadAggregate || PayloadAggregate == MaterialAttributesAggregate::Get() ? MCT_MaterialAttributes : MCT_Unknown;
}

bool UMaterialExpressionDynamicLayers::IsResultMaterialAttributes(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	return GetOutputValueType(OutputIndex) == MCT_MaterialAttributes;
}

#endif // WITH_EDITOR

#undef LOCTEXT_NAMESPACE
