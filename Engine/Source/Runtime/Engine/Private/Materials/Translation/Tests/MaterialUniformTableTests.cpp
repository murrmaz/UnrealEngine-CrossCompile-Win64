// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Engine/Engine.h"
#include "Engine/Texture.h"
#include "Engine/Texture2D.h"
#include "MaterialShared.h"
#include "Materials/Material.h"
#include "Materials/MaterialBuildData.h"
#include "Materials/MaterialExpressionMultiply.h"
#include "Materials/MaterialExpressionScalarParameter.h"
#include "Materials/MaterialExpressionTextureSample.h"
#include "Materials/MaterialExpressionVectorParameter.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialRenderProxy.h"
#include "Materials/MaterialUniformBuffer.h"
#include "Misc/App.h"
#include "Misc/MemStack.h"
#include "RenderingThread.h"
#include "RHIResources.h"
#include "Templates/SharedPointer.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"

RENDERASSETS_API void FillMaterialUniformBuffer(const FMaterialRenderContext& Context, const FMaterialUniformTable& UniformTable, TConstArrayView<IAllocatedVirtualTexture*> AllocatedVTs, TConstArrayView<FVTAllocationFallback> InVTAllocationFallbacks, FMaterialUniformBuffer& Buffer);

namespace MaterialUniformTableTests
{
	template <typename ExpressionType>
	static ExpressionType* AddExpression(UMaterial& Material)
	{
		ExpressionType* Expression = NewObject<ExpressionType>(&Material);
		Material.GetPartial<FMaterialBuildData>().GetExpressionCollection().AddExpression(Expression);
		Expression->Material = &Material;
		return Expression;
	}

	// Returns the slot the value of the named numeric parameter is written to, null if the table has none.
	static const FMaterialUniformParameterEvaluation* FindNumericSlot(const FMaterialUniformTable& UniformTable, FName ParameterName)
	{
		return UniformTable.NumericParameterSlots.FindByPredicate([&UniformTable, ParameterName](const FMaterialUniformParameterEvaluation& Slot)
		{
			return UniformTable.NumericParameters[Slot.ParameterIndex].ParameterInfo.GetName() == ParameterName;
		});
	}

	// The primitive words the render thread filled for a proxy, quantized like the mobile preview does when asked to.
	// Empty if its material had no uniform table to fill from.
	static TArray<float> FillUniformBuffer(const FMaterialRenderProxy* Proxy, bool bQuantizeToHalf = false)
	{
		TSharedRef<TArray<float>> Words = MakeShared<TArray<float>>();
		ENQUEUE_RENDER_COMMAND(MaterialUniformTableTestFill)(
			[Proxy, Words, bQuantizeToHalf](FRHICommandListImmediate&)
			{
				const FMaterial* Material = Proxy->GetMaterialNoFallback(GMaxRHIFeatureLevel);
				const FMaterialShaderMap* ShaderMap = Material ? Material->GetRenderingThreadShaderMap() : nullptr;
				if (!ShaderMap || !ShaderMap->GetCompilationOutput().UsesUniformTable())
				{
					return;
				}

				FMaterialUniformTable UniformTable = ShaderMap->GetCompilationOutput().UniformTable;
				UniformTable.PreshaderData.bQuantizePreshaderToHalf = bQuantizeToHalf;
				FMemMark Mark(FMemStack::Get());
				FMaterialUniformBuffer Buffer(FMemStack::Get(), *ShaderMap->GetUniformBufferLayout(), UniformTable.NumPrimitiveFloat4s, UniformTable.PreshaderData.Preshader2TemporarySize);
				FillMaterialUniformBuffer(FMaterialRenderContext(Proxy, *Material, false), UniformTable, {}, {}, Buffer);
				*Words = Buffer.GetPrimitiveWords();
			});
		FlushRenderingCommands();
		return MoveTemp(*Words);
	}
}

// A material translated with MIR keeps its uniforms in a uniform table, and its render proxy writes the value of each
// parameter to the slot the table gives it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialUniformTableFillTest, "System.Engine.Materials.MIR.UniformTableFill", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialUniformTableFillTest::RunTest(const FString& Parameters)
{
	using namespace MaterialUniformTableTests;

	if (!FApp::CanEverRender())
	{
		AddInfo(TEXT("Skipped: compiling the shader map needs rendering."));
		return true;
	}

	const TStrongObjectPtr<UMaterial> TestMaterial(NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient));
	UMaterial* Material = TestMaterial.Get();
	Material->bMaterialTranslatorProfileOverridden = true;
	Material->MaterialTranslatorProfile = EMaterialTranslatorProfile::Compatibility;

	UMaterialExpressionScalarParameter* Roughness = AddExpression<UMaterialExpressionScalarParameter>(*Material);
	Roughness->ParameterName = FName("Roughness");
	Roughness->DefaultValue = 0.25f;

	UMaterialExpressionVectorParameter* Tint = AddExpression<UMaterialExpressionVectorParameter>(*Material);
	Tint->ParameterName = FName("Tint");
	Tint->DefaultValue = FLinearColor(0.125f, 0.5f, 0.75f, 1.0f);

	UMaterialExpressionTextureSample* Sample = AddExpression<UMaterialExpressionTextureSample>(*Material);
	Sample->Texture = GEngine->DefaultTexture;

	UMaterialExpressionMultiply* TintedSample = AddExpression<UMaterialExpressionMultiply>(*Material);
	TintedSample->A.Connect(0, Tint);
	TintedSample->B.Connect(0, Sample);

	Material->GetPartial<FMaterialBuildData>().GetExpressionInputForProperty(MP_Roughness)->Connect(0, Roughness);
	Material->GetPartial<FMaterialBuildData>().GetExpressionInputForProperty(MP_BaseColor)->Connect(0, TintedSample);
	Material->PreEditChange(nullptr);
	Material->PostEditChange();

	FMaterialResource* Resource = Material->GetMaterialResource(GMaxRHIShaderPlatform);
	UTEST_NOT_NULL(TEXT("The material has a resource for the running shader platform"), Resource);
	if (!Resource->IsGameThreadShaderMapComplete())
	{
		Resource->SubmitCompileJobs_GameThread(EShaderCompileJobPriority::High);
	}
	Resource->FinishCompilation();

	const FMaterialShaderMap* ShaderMap = Resource->GetGameThreadShaderMap();
	UTEST_NOT_NULL(TEXT("The material compiled a shader map"), ShaderMap);
	UTEST_TRUE(TEXT("The shader map was translated with MIR"), ShaderMap->GetShaderMapId().bUsingNewHLSLGenerator);

	const FMaterialCompilationOutput& CompilationOutput = ShaderMap->GetCompilationOutput();
	UTEST_TRUE(TEXT("The uniforms are in a uniform table"), CompilationOutput.UsesUniformTable());

	const FMaterialUniformTable& UniformTable = CompilationOutput.UniformTable;
	const FMaterialUniformParameterEvaluation* RoughnessSlot = FindNumericSlot(UniformTable, FName("Roughness"));
	const FMaterialUniformParameterEvaluation* TintSlot = FindNumericSlot(UniformTable, FName("Tint"));
	UTEST_NOT_NULL(TEXT("The scalar parameter has a slot"), RoughnessSlot);
	UTEST_NOT_NULL(TEXT("The vector parameter has a slot"), TintSlot);
	UTEST_EQUAL(TEXT("The scalar parameter takes one component"), (int32)RoughnessSlot->ComponentCount, 1);
	UTEST_EQUAL(TEXT("The vector parameter takes the three components read"), (int32)TintSlot->ComponentCount, 3);

	// The texture and its sampler follow the primitive values, inside the buffer.
	const TConstArrayView<FMaterialTextureParameterInfo> Textures = UniformTable.TextureParameters[(uint32)EMaterialTextureParameterType::Standard2D];
	UTEST_EQUAL(TEXT("The table has the sampled texture"), Textures.Num(), 1);
	const uint32 BufferSize = ShaderMap->GetUniformBufferLayout()->ConstantBufferSize;
	UTEST_TRUE(TEXT("The texture is laid out after the primitive values"), Textures[0].ResourceOffset >= UniformTable.NumPrimitiveFloat4s * sizeof(FVector4f));
	UTEST_TRUE(TEXT("The texture and its sampler are inside the buffer"), Textures[0].ResourceOffset + 2 * sizeof(void*) <= BufferSize);
	UTEST_TRUE(TEXT("The shared samplers are inside the buffer"), UniformTable.SharedSamplersOffset + 2 * sizeof(void*) <= BufferSize);

	const TArray<float> DefaultWords = FillUniformBuffer(Material->GetRenderProxy());
	UTEST_TRUE(TEXT("The proxy of the material filled the buffer"), DefaultWords.Num() >= (int32)UniformTable.NumPrimitiveFloat4s * 4);
	UTEST_EQUAL(TEXT("The scalar parameter defaults"), DefaultWords[RoughnessSlot->BufferOffset], 0.25f);
	UTEST_EQUAL(TEXT("The vector parameter defaults, red"), DefaultWords[TintSlot->BufferOffset + 0], 0.125f);
	UTEST_EQUAL(TEXT("The vector parameter defaults, green"), DefaultWords[TintSlot->BufferOffset + 1], 0.5f);
	UTEST_EQUAL(TEXT("The vector parameter defaults, blue"), DefaultWords[TintSlot->BufferOffset + 2], 0.75f);

	const TStrongObjectPtr<UMaterialInstanceDynamic> Instance(UMaterialInstanceDynamic::Create(Material, GetTransientPackage()));
	Instance->SetScalarParameterValue(FName("Roughness"), 0.875f);
	Instance->SetVectorParameterValue(FName("Tint"), FLinearColor(0.25f, 0.375f, 0.625f, 1.0f));

	const TArray<float> InstanceWords = FillUniformBuffer(Instance->GetRenderProxy());
	UTEST_TRUE(TEXT("The proxy of the instance filled the buffer"), InstanceWords.Num() == DefaultWords.Num());
	UTEST_EQUAL(TEXT("The instance overrides the scalar parameter"), InstanceWords[RoughnessSlot->BufferOffset], 0.875f);
	UTEST_EQUAL(TEXT("The instance overrides the vector parameter, red"), InstanceWords[TintSlot->BufferOffset + 0], 0.25f);
	UTEST_EQUAL(TEXT("The instance overrides the vector parameter, green"), InstanceWords[TintSlot->BufferOffset + 1], 0.375f);
	UTEST_EQUAL(TEXT("The instance overrides the vector parameter, blue"), InstanceWords[TintSlot->BufferOffset + 2], 0.625f);

	// The mobile preview quantizes the half precision values only, and the table has none.
	Instance->SetScalarParameterValue(FName("Roughness"), 0.1f);
	const TArray<float> QuantizedWords = FillUniformBuffer(Instance->GetRenderProxy(), /*bQuantizeToHalf*/ true);
	UTEST_TRUE(TEXT("The table has no half precision value"), UniformTable.NumHalfHeadFloat4s == 0 && UniformTable.NumHalfTailFloat4s == 0);
	UTEST_TRUE(TEXT("The proxy of the instance filled the quantized buffer"), QuantizedWords.Num() == DefaultWords.Num());
	UTEST_EQUAL(TEXT("A full precision value is not quantized to half"), QuantizedWords[RoughnessSlot->BufferOffset], 0.1f);

	// Caching the uniform expressions of the proxy uploads a buffer of the layout of the table.
	const FMaterialRenderProxy* InstanceProxy = Instance->GetRenderProxy();
	const FRHIUniformBufferLayout* Layout = ShaderMap->GetUniformBufferLayout();
	TSharedRef<bool> bUploaded = MakeShared<bool>(false);
	ENQUEUE_RENDER_COMMAND(MaterialUniformTableTestUpload)(
		[InstanceProxy, Layout, bUploaded](FRHICommandListImmediate&)
		{
			FMaterialRenderProxy::UpdateDeferredCachedUniformExpressions();
			const FUniformExpressionCache& Cache = InstanceProxy->UniformExpressionCache[GMaxRHIFeatureLevel];
			*bUploaded = IsValidRef(Cache.UniformBuffer) && Cache.UniformBuffer->GetLayoutPtr() == Layout && Cache.CachedUniformExpressionShaderMap != nullptr;
		});
	FlushRenderingCommands();
	UTEST_TRUE(TEXT("The proxy of the instance has a uniform buffer of the layout of the table"), *bUploaded);

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
