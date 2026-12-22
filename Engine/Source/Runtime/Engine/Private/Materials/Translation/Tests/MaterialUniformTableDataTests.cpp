// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Engine/Engine.h"
#include "Engine/Texture.h"
#include "Engine/Texture2D.h"
#include "Engine/TextureCollection.h"
#include "Engine/VirtualTextureCollection.h"
#include "MaterialShared.h"
#include "Materials/Material.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionDoubleVectorParameter.h"
#include "Materials/MaterialExpressionMultiply.h"
#include "Materials/MaterialExpressionScalarParameter.h"
#include "Materials/MaterialExpressionTextureCollectionParameter.h"
#include "Materials/MaterialExpressionTextureObject.h"
#include "Materials/MaterialExpressionTextureSampleParameter2D.h"
#include "Materials/MaterialExpressionVectorParameter.h"
#include "Materials/Translation/VirtualTextureTranslation.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialModuleData.h"
#include "Materials/Translation/SparseVolumeTextureTranslation.h"
#include "Materials/Translation/MaterialUniforms.h"
#include "Materials/Translation/MaterialUniforms.h"
#include "Materials/Translation/Tests/MaterialTranslationTestHarness.h"
#include "MIR/MIRCommon.h"
#include "MIR/MIREmitter.h"
#include "MIR/MIRModule.h"
#include "MIR/MIRValues.h"
#include "HAL/FileManager.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "RenderUtils.h"
#include "RHIShaderPlatform.h"
#include "ShaderCore.h"
#include "SparseVolumeTexture/SparseVolumeTexture.h"
#include "Templates/Function.h"
#include "Templates/UniquePtr.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"

// A material with a scalar folded into a preshader, a vector parameter and a 2D texture parameter.
static TStrongObjectPtr<UMaterial> BuildUniformTableDataTestMaterial()
{
	using namespace UE::MaterialTranslationTests;

	TStrongObjectPtr<UMaterial> Material = NewTestMaterial();

	UMaterialExpressionScalarParameter* Roughness = AddExpression<UMaterialExpressionScalarParameter>(*Material);
	Roughness->ParameterName = TEXT("Roughness");
	Roughness->DefaultValue = 0.25f;

	UMaterialExpressionConstant* Two = AddExpression<UMaterialExpressionConstant>(*Material);
	Two->R = 2.0f;

	// Folds into a preshader.
	UMaterialExpressionMultiply* ScaledRoughness = AddExpression<UMaterialExpressionMultiply>(*Material);
	ScaledRoughness->A.Connect(0, Roughness);
	ScaledRoughness->B.Connect(0, Two);

	UMaterialExpressionVectorParameter* Tint = AddExpression<UMaterialExpressionVectorParameter>(*Material);
	Tint->ParameterName = TEXT("Tint");
	Tint->DefaultValue = FLinearColor(1.0f, 0.5f, 0.25f, 1.0f);

	UMaterialExpressionTextureSampleParameter2D* Albedo = AddExpression<UMaterialExpressionTextureSampleParameter2D>(*Material);
	Albedo->ParameterName = TEXT("Albedo");
	Albedo->Texture = GEngine->DefaultTexture;
	Albedo->AutoSetSampleType();

	UMaterialExpressionMultiply* TintedAlbedo = AddExpression<UMaterialExpressionMultiply>(*Material);
	TintedAlbedo->A.Connect(0, Albedo);
	TintedAlbedo->B.Connect(0, Tint);

	Material->GetEditorOnlyData()->BaseColor.Connect(0, TintedAlbedo);
	Material->GetEditorOnlyData()->Roughness.Connect(0, ScaledRoughness);
	Material->UpdateCachedExpressionData();
	return Material;
}

// A material that reads a double vector parameter as a double3, the red channel of another double vector parameter, and
// the element count of a texture collection parameter.
static TStrongObjectPtr<UMaterial> BuildUniformTableDataDoubleAndCollectionTestMaterial(UTextureCollection* InTextureCollection)
{
	using namespace UE::MaterialTranslationTests;

	TStrongObjectPtr<UMaterial> Material = NewTestMaterial();

	UMaterialExpressionDoubleVectorParameter* Origin = AddExpression<UMaterialExpressionDoubleVectorParameter>(*Material);
	Origin->ParameterName = TEXT("Origin");
	Origin->DefaultValue = FVector4d(1.0e6, 2.0, 3.0, 4.0);

	UMaterialExpressionDoubleVectorParameter* Offset = AddExpression<UMaterialExpressionDoubleVectorParameter>(*Material);
	Offset->ParameterName = TEXT("Offset");
	Offset->DefaultValue = FVector4d(0.5, 6.0, 7.0, 8.0);

	UMaterialExpressionTextureCollectionParameter* Collection = AddExpression<UMaterialExpressionTextureCollectionParameter>(*Material);
	Collection->ParameterName = TEXT("Collection");
	Collection->TextureCollection = InTextureCollection;

	Material->GetEditorOnlyData()->EmissiveColor.Connect(0, Origin);
	Material->GetEditorOnlyData()->Roughness.Connect(1, Offset);
	Material->GetEditorOnlyData()->Metallic.Connect(1, Collection);
	Material->UpdateCachedExpressionData();
	return Material;
}

// Returns the call that starts with InPrefix in InHLSL up to its closing parenthesis, empty if there is none.
static FString FindCallHLSL(FString const& InHLSL, FStringView InPrefix)
{
	const int32 Start = InHLSL.Find(InPrefix, ESearchCase::CaseSensitive);
	if (Start == INDEX_NONE)
	{
		return FString();
	}

	int32 Depth = 0;
	for (int32 Index = Start; Index < InHLSL.Len(); ++Index)
	{
		if (InHLSL[Index] == TEXT('('))
		{
			++Depth;
		}
		else if (InHLSL[Index] == TEXT(')'))
		{
			--Depth;
			if (Depth == 0)
			{
				return InHLSL.Mid(Start, Index - Start + 1);
			}
		}
	}
	return FString();
}

// A material that samples a 2D texture parameter in the vertex stage, through its world position offset.
static TStrongObjectPtr<UMaterial> BuildUniformTableDataVertexTextureTestMaterial()
{
	using namespace UE::MaterialTranslationTests;

	TStrongObjectPtr<UMaterial> Material = NewTestMaterial();

	UMaterialExpressionTextureSampleParameter2D* Offset = AddExpression<UMaterialExpressionTextureSampleParameter2D>(*Material);
	Offset->ParameterName = TEXT("VertexOffset");
	Offset->Texture = GEngine->DefaultTexture;
	Offset->AutoSetSampleType();
	Offset->MipValueMode = TMVM_MipLevel;
	Offset->ConstMipValue = 0;

	Material->GetEditorOnlyData()->WorldPositionOffset.Connect(0, Offset);
	Material->UpdateCachedExpressionData();
	return Material;
}

namespace UE::MaterialUniformTableDataTests
{
	using namespace UE::MaterialTranslationTests;
	using MIR::FValueRef;

	static constexpr EShaderPlatform TestShaderPlatform = SP_PCD3D_SM6;

	// A table data that owns its uniform table and its texture index space, and prints the reads of its uniforms as
	// "TT_<Kind>(<Index>)", for instance "TT_Load(3)", so that a test can tell them from reads of the material uniform buffer.
	class FTestUniformTableData final : public FMaterialUniformTableData
	{
	public:
		explicit FTestUniformTableData(FMaterialModuleData& InModuleData)
			: FMaterialUniformTableData(InModuleData)
		{
			OwnedReferencedTextures.Emplace();
		}

		virtual void AppendPreshaderSlotHLSL(FString& OutHLSL, MIR::EStage InStage, EMaterialPreshaderRegion InRegion, uint32 InSlotIndex) const override
		{
			const FStringView Kind = InRegion == EMaterialPreshaderRegion::HalfHead ? TEXTVIEW("LoadHalfHead") : InRegion == EMaterialPreshaderRegion::HalfTail ? TEXTVIEW("LoadHalfTail") : TEXTVIEW("Load");
			AppendRead(OutHLSL, Kind, {}, static_cast<int32>(InSlotIndex));
		}

		virtual void AppendTextureHLSL(FString& OutHLSL, MIR::EStage InStage, FStringView InTypeName, int32 InUniformIndex) const override
		{
			AppendRead(OutHLSL, InTypeName, {}, InUniformIndex);
		}

		virtual void AppendTextureSamplerHLSL(FString& OutHLSL, MIR::EStage InStage, FStringView InTypeName, int32 InUniformIndex) const override
		{
			AppendRead(OutHLSL, InTypeName, TEXTVIEW("Sampler"), InUniformIndex);
		}

		virtual void AppendTextureCollectionHLSL(FString& OutHLSL, MIR::EStage InStage, int32 InUniformIndex) const override
		{
			AppendRead(OutHLSL, TEXTVIEW("TextureCollection"), {}, InUniformIndex);
		}

		virtual void AppendResourceHLSL(FString& OutHLSL, MIR::EStage InStage, EMaterialTableResource InResource, int32 InIndex) const override
		{
			AppendRead(OutHLSL, GetResourceName(InResource), {}, InIndex);
		}

	private:
		static void AppendRead(FString& OutHLSL, FStringView InKind, FStringView InSuffix, int32 InIndex)
		{
			OutHLSL += TEXTVIEW("TT_");
			OutHLSL += InKind;
			OutHLSL += InSuffix;
			OutHLSL += TEXTVIEW("(");
			OutHLSL.AppendInt(InIndex);
			OutHLSL += TEXTVIEW(")");
		}

		static FStringView GetResourceName(EMaterialTableResource InResource)
		{
			switch (InResource)
			{
			case EMaterialTableResource::VirtualTexturePhysical: return TEXTVIEW("VTPhysical");
			case EMaterialTableResource::VirtualTexturePhysicalSampler: return TEXTVIEW("VTPhysicalSampler");
			case EMaterialTableResource::VirtualTexturePageTable0: return TEXTVIEW("VTPageTable0");
			case EMaterialTableResource::VirtualTexturePageTable1: return TEXTVIEW("VTPageTable1");
			case EMaterialTableResource::VirtualTexturePageTableIndirection: return TEXTVIEW("VTPageTableIndirection");
			case EMaterialTableResource::VirtualTextureCollection: return TEXTVIEW("VTCollection");
			case EMaterialTableResource::VirtualTextureCollectionPageTable: return TEXTVIEW("VTCollectionPageTable");
			case EMaterialTableResource::VirtualTextureCollectionPhysical: return TEXTVIEW("VTCollectionPhysical");
			case EMaterialTableResource::VirtualTextureCollectionSampler: return TEXTVIEW("VTCollectionSampler");
			case EMaterialTableResource::SparseVolumeTexturePageTable: return TEXTVIEW("SVTPageTable");
			case EMaterialTableResource::SparseVolumeTexturePhysicalA: return TEXTVIEW("SVTPhysicalA");
			case EMaterialTableResource::SparseVolumeTexturePhysicalB: return TEXTVIEW("SVTPhysicalB");
			case EMaterialTableResource::SparseVolumeTexturePhysicalSampler: return TEXTVIEW("SVTPhysicalSampler");
			default: return TEXTVIEW("Unknown");
			}
		}
	};

	// Begins the compute stage graph function InName, bound to a new FTestUniformTableData its uniforms register in.
	static MIR::FFunction* BeginBoundFunction(FMaterialEmitter& InOutEm, FStringView InName, MIR::FType InReturnType, TConstArrayView<MIR::FFunctionParameter> InParameters = {})
	{
		MIR::FFunctionGraphDesc Desc;
		Desc.Name = InName;
		Desc.ReturnType = InReturnType;
		Desc.BodyStage = MIR::Stage_Compute;
		for (MIR::FFunctionParameter const& Parameter : InParameters)
		{
			Desc.PushInputOnlyParameter(Parameter.Name, Parameter.Type);
		}

		MIR::FFunction* const Function = InOutEm.BeginFunctionGraph(Desc);
		if (!Function)
		{
			return nullptr;
		}

		MIR::FModule& Module = InOutEm.GetModule();
		const MIR::FUniformTableId Table = Module.AddUniformTable({ .bAllowHalfUniforms = false });
		FMaterialModuleData& ModuleData = FMaterialModuleData::Get(Module);
		ModuleData.BeginFunctionUniformTableData(Module, *static_cast<MIR::FFunctionGraph const*>(Function), MakeUnique<FTestUniformTableData>(ModuleData), Table);
		return Function;
	}

	// Ends the function InFunction begun with BeginBoundFunction, returning InReturnValue.
	static void EndBoundFunction(FMaterialEmitter& InOutEm, MIR::FFunction* InFunction, FValueRef InReturnValue)
	{
		(void)InOutEm.EndFunctionGraph(InFunction, InReturnValue);
		FMaterialModuleData::Get(InOutEm.GetModule()).EndFunctionUniformTableData(InOutEm.GetModule(), *static_cast<MIR::FFunctionGraph const*>(InFunction));
	}

	// Emits a float4 value of the root or of the body of the bound function.
	using FBoundTestBuildFunction = TFunction<FValueRef(FMaterialEmitter&)>;

	// Adds a test output that builds the bound function "float4 F()", returning what InBuildBody emits, and outputs F()
	// from the compute stage only, added to what InBuildRoot emits, if set, which the root reads in both the pixel and the
	// compute stages.
	static void BuildBoundFunctionTestMaterial(UMaterial& InOutMaterial, FBoundTestBuildFunction InBuildBody, FBoundTestBuildFunction InBuildRoot = {})
	{
		FTranslationTestHarness::AddTestOutput(InOutMaterial, [InBuildBody = MoveTemp(InBuildBody), InBuildRoot = MoveTemp(InBuildRoot)](FMaterialEmitter& Em)
		{
			const MIR::FType Float4 = MIR::FType::MakeFloatVector(4);

			MIR::FFunction* Function = BeginBoundFunction(Em, TEXTVIEW("F"), Float4);
			if (!Function)
			{
				return;
			}
			EndBoundFunction(Em, Function, InBuildBody(Em));

			// A body is called only from the stage it is built for, and an ordinary custom output is evaluated in both the
			// pixel and the compute stages, so only the compute stage value calls it.
			const FValueRef RootValue = InBuildRoot ? Em.Cast(InBuildRoot(Em), Float4) : Em.ConstantZero(Float4);
			const FValueRef Call = Em.Call(Function, {});
			const FValueRef Outputs[] = { Em.StageSwitch(Float4, RootValue, RootValue, Em.Add(RootValue, Call)) };
			Em.SetCustomOutputs(TEXTVIEW("BoundFunctionTestOutput"), Outputs, EMaterialOutputFrequency::PerPixel);
		});
	}

	// Translates the material and lowers it to HLSL. OutFunctions is the custom_functions shader parameter, which holds
	// the graph functions.
	static bool TranslateBoundFunctionTestMaterial(FAutomationTestBase& InOutTest, FTranslation& OutTranslation, UMaterial& InMaterial, FString& OutFunctions)
	{
		if (!OutTranslation.TranslateOrError(InOutTest, InMaterial))
		{
			return false;
		}

		(void)OutTranslation.TranslateToHLSL();
		FString const* Functions = OutTranslation.ShaderParameters.Find(TEXT("custom_functions"));
		if (!Functions)
		{
			InOutTest.AddError(TEXT("No custom_functions shader parameter was generated."));
			return false;
		}
		OutFunctions = *Functions;
		return true;
	}

	// Returns InValue multiplied by the first texture coordinate, read on the GPU.
	static FValueRef ScaleByTexCoord(FMaterialEmitter& InOutEm, FValueRef InValue)
	{
		return InOutEm.Multiply(InValue, InOutEm.Subscript(InOutEm.TexCoord(0), 0));
	}

	// Returns components of the first texture coordinate and of the world position.
	static FValueRef BuildPaletteWideReads(FMaterialEmitter& InOutEm)
	{
		const FValueRef UV = InOutEm.TexCoord(0);
		const FValueRef Position = InOutEm.Cast(InOutEm.WorldPosition(WPT_Default), MIR::FType::MakeFloatVector(3));
		return InOutEm.Vector4(InOutEm.Subscript(UV, 0), InOutEm.Subscript(UV, 1), InOutEm.Subscript(Position, 0), InOutEm.Subscript(Position, 2));
	}

	// Returns a float4 of the size of InTexture, a value read from it that registers it.
	static FValueRef ReadTextureSize(FMaterialEmitter& InOutEm, FValueRef InTexture)
	{
		const FValueRef Size = ScaleByTexCoord(InOutEm, InOutEm.TextureValueUniform(MIR::FType::MakeFloatVector(2), EMaterialUniformSourceKind::TextureSize, InTexture));
		return InOutEm.Vector4(InOutEm.Subscript(Size, 0), InOutEm.Subscript(Size, 1), InOutEm.ConstantFloat(0.0f), InOutEm.ConstantFloat(1.0f));
	}

	// Returns a transient virtual texture.
	static TStrongObjectPtr<UTexture2D> NewVirtualTestTexture()
	{
		TStrongObjectPtr<UTexture2D> Texture(NewObject<UTexture2D>(GetTransientPackage(), NAME_None, RF_Transient));
		Texture->VirtualTextureStreaming = true;
		return Texture;
	}

	// Adds InTexture to the textures the material references, which the root table data binds its textures through.
	static void AddReferencedTexture(UMaterial& InOutMaterial, UTexture* InTexture)
	{
		UMaterialExpressionTextureObject* const TextureObject = AddExpression<UMaterialExpressionTextureObject>(InOutMaterial);
		TextureObject->Texture = InTexture;
		TextureObject->SamplerType = SAMPLERTYPE_VirtualColor;
		InOutMaterial.UpdateCachedExpressionData();
	}

	// Returns InTexture sampled at mip 0 with feedback. A single page table read serves every stage.
	static FValueRef SampleVirtualTextureLevel(FMaterialEmitter& InOutEm, FValueRef InTexture, ESamplerSourceMode InSamplerSourceMode = SSM_FromTextureAsset)
	{
		MIR::FTextureSampleAttributes Attributes;
		Attributes.SamplerSourceMode = InSamplerSourceMode;
		return InOutEm.TextureSampleLevel(InTexture, InOutEm.TexCoord(0), InOutEm.ConstantFloat(0.0f), false, Attributes);
	}

	// Returns the HLSL snippets of a translation lowered to HLSL, one per line.
	static FString JoinShaderParameters(FTranslation const& InTranslation)
	{
		FString All;
		for (TPair<FString, FString> const& Parameter : InTranslation.ShaderParameters)
		{
			All += Parameter.Value;
			All += TEXT("\n");
		}
		return All;
	}

	// Returns a float4 with every component InValue.
	static FValueRef Splat(FMaterialEmitter& InOutEm, FValueRef InValue)
	{
		return InOutEm.Vector4(InValue, InValue, InValue, InValue);
	}

	// Emits the value the root computes before the bound function begins.
	using FCrossReadRootFunction = TFunction<FValueRef(FMaterialEmitter&)>;

	// Emits the float4 the bound function returns, given the value the root emitted before the function began and the
	// float4 parameter X of the function. Sets OutLeaked to a value the root reads once the function ends, if any.
	using FCrossReadBodyFunction = TFunction<FValueRef(FMaterialEmitter&, FValueRef InRootValue, FValueRef InX, FValueRef& OutLeaked)>;

	// Like BuildBoundFunctionTestMaterial, with values crossing the function: the root emits InBuildRoot before the
	// function begins, the function is "float4 F(float4 X)" returning what InBuildBody emits, the root adds what the
	// body leaked to its value, and the compute stage adds F(root value) to it.
	static void BuildCrossReadTestMaterial(UMaterial& InOutMaterial, FCrossReadRootFunction InBuildRoot, FCrossReadBodyFunction InBuildBody)
	{
		FTranslationTestHarness::AddTestOutput(InOutMaterial, [InBuildRoot = MoveTemp(InBuildRoot), InBuildBody = MoveTemp(InBuildBody)](FMaterialEmitter& Em)
		{
			const MIR::FType Float4 = MIR::FType::MakeFloatVector(4);
			const FValueRef RootValue = InBuildRoot(Em);

			const MIR::FFunctionParameter Parameters[] = { { .Name = FName(TEXT("X")), .Type = Float4 } };
			MIR::FFunction* Function = BeginBoundFunction(Em, TEXTVIEW("F"), Float4, Parameters);
			if (!Function)
			{
				return;
			}
			FValueRef Leaked;
			EndBoundFunction(Em, Function, InBuildBody(Em, RootValue, Em.FunctionParameter(Function, 0), Leaked));

			const FValueRef RootSum = Leaked.IsValid() ? Em.Add(RootValue, Leaked) : RootValue;
			const FValueRef Call = Em.Call(Function, { RootValue });
			const FValueRef Outputs[] = { Em.StageSwitch(Float4, RootSum, RootSum, Em.Add(RootSum, Call)) };
			Em.SetCustomOutputs(TEXTVIEW("CrossReadTestOutput"), Outputs, EMaterialOutputFrequency::PerPixel);
		});
	}

	// Returns a float4 of the scalar parameter with the given name, multiplied by a texture coordinate read on the GPU.
	static FValueRef ReadScaledParameter(FMaterialEmitter& InOutEm, TCHAR const* InName)
	{
		return Splat(InOutEm, ScaleByTexCoord(InOutEm, InOutEm.NamedPrimitiveUniform(InName, InOutEm.ConstantFloat(0.5f))));
	}

	// Reads a uniform of the table of the entry point analyzing it, for no parameter.
	struct FTableUniformReadTestExtern
	{
		MIR::FExternInfo GetInfo() const
		{
			return {
				.Name = TEXT("TableUniformReadTest"),
				.Type = MIR::FType::MakeFloatVector(4),
			};
		}

		void Analyze(MIR::FExternAnalysisContext& Context)
		{
			(void)MaterialTranslation::ReadPackedUniform(Context, EMaterialUniformSourceKind::RuntimeVirtualTextureUniform, nullptr);
		}

		void ToHLSL(MIR::FExternPrinterHLSL& Printer) const
		{
			Printer << TEXT("float4(0.0f, 0.0f, 0.0f, 0.0f)");
		}
	};
}

// The root table data prints reads of the material uniform buffer, and the printer reads the uniforms through it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialUniformTableDataRootLoweringTest, "System.Engine.Materials.UniformTableData.RootLowering", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialUniformTableDataRootLoweringTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialTranslationTests;

	const FString UB(MaterialTranslation::GetMaterialUBName(MIR::Stage_Pixel));
	const FString UBVS(MaterialTranslation::GetMaterialUBName(MIR::Stage_Vertex));

	const TStrongObjectPtr<UMaterial> Material = BuildUniformTableDataTestMaterial();
	{
		FTranslation Translation;
		UTEST_TRUE(TEXT("The material translates"), Translation.TranslateOrError(*this, *Material));
		const FString All = Translation.TranslateToHLSL();
		UTEST_TRUE(TEXT("numeric read"), All.Contains(UB + TEXT(".PreshaderBuffer[")));
		UTEST_TRUE(TEXT("texture and its sampler"), All.Contains(UB + TEXT(".Texture2D_0,")) || All.Contains(UB + TEXT(".Texture2D_0, ")));
		UTEST_TRUE(TEXT("sampler"), All.Contains(UB + TEXT(".Texture2D_0Sampler")));
	}

	Material->FloatPrecisionMode = EMaterialFloatPrecisionMode::MFPM_Half_WithShaderParameters;
	{
		FTranslation Translation;
		UTEST_TRUE(TEXT("The half precision material translates"), Translation.TranslateOrError(*this, *Material));
		const FString All = Translation.TranslateToHLSL();
		UTEST_TRUE(TEXT("half region read"), All.Contains(UB + TEXT(".PreshaderHalfHead[")) || All.Contains(UB + TEXT(".PreshaderHalfTail[")));
	}

	// A double read is assembled from float4 slots of the full region, each one printed by the table data.
	const TStrongObjectPtr<UTextureCollection> TextureCollection(NewObject<UTextureCollection>(GetTransientPackage()));
	const TStrongObjectPtr<UMaterial> DoubleMaterial = BuildUniformTableDataDoubleAndCollectionTestMaterial(TextureCollection.Get());
	{
		FTranslation Translation;
		UTEST_TRUE(TEXT("The double and collection material translates"), Translation.TranslateOrError(*this, *DoubleMaterial));
		const FString All = Translation.TranslateToHLSL();
		const FString Slot = UB + TEXT(".PreshaderBuffer[");

		// The double3 is folded into a 3 component preshader, its second half spans two slots.
		UTEST_EQUAL(TEXT("double3 read"), FindCallHLSL(All, TEXTVIEW("DFToWS(MakeDFVector3(")),
			TEXT("DFToWS(MakeDFVector3(") + Slot + TEXT("0].xyz, float3(") + Slot + TEXT("0].w, ") + Slot + TEXT("1].xy)))"));
		UTEST_EQUAL(TEXT("double scalar read"), FindCallHLSL(All, TEXTVIEW("DFToWS(MakeDFScalar(")),
			TEXT("DFToWS(MakeDFScalar(") + Slot + TEXT("1].z, ") + Slot + TEXT("1].w))"));

		UTEST_TRUE(TEXT("texture collection"), All.Contains(TEXT("GetCountFromResourceCollection(") + UB + TEXT(".TextureCollection_0)")));
	}

	// A double2 and a double4 read, each offset by the texture coordinates on the GPU.
	{
		const TStrongObjectPtr<UMaterial> DoublesMaterial = NewTestMaterial();
		FTranslationTestHarness::AddTestOutput(*DoublesMaterial, [](FMaterialEmitter& Em)
		{
			const MIR::FValueRef UV = Em.TexCoord(0);
			const MIR::FValueRef U = Em.Subscript(UV, 0);
			const MIR::FValueRef V = Em.Subscript(UV, 1);
			const MIR::FValueRef Offset2 = Em.Swizzle(Em.NamedPrimitiveUniform(TEXT("Offset2"), Em.ConstantDouble4(FVector4d(1.0e6, 2.0, 3.0, 4.0))), MIR::FSwizzleMask::XY());
			const MIR::FValueRef Offset4 = Em.NamedPrimitiveUniform(TEXT("Offset4"), Em.ConstantDouble4(FVector4d(5.0, 6.0e6, 7.0, 8.0)));
			const MIR::FValueRef Outputs[] =
			{
				Em.Cast(Em.Add(Offset2, Em.Cast(UV, MIR::FType::MakeDoubleVector(2))), MIR::FType::MakeFloatVector(2)),
				Em.Cast(Em.Add(Offset4, Em.Cast(Em.Vector4(U, V, U, V), MIR::FType::MakeDoubleVector(4))), MIR::FType::MakeFloatVector(4)),
			};
			Em.SetCustomOutputs(TEXTVIEW("DoubleOutput"), Outputs, EMaterialOutputFrequency::PerPixel);
		});

		FTranslation Translation;
		UTEST_TRUE(TEXT("The double2 and double4 material translates"), Translation.TranslateOrError(*this, *DoublesMaterial));
		const FString All = Translation.TranslateToHLSL();
		UTEST_TRUE(TEXT("double2 read"), All.Contains(TEXT("MakeDFVector2(") + UB + TEXT(".PreshaderBuffer[")));
		UTEST_TRUE(TEXT("double4 read"), All.Contains(TEXT("MakeDFVector4(") + UB + TEXT(".PreshaderBuffer[")));
	}

	// A texture sampled in the vertex stage is read from the vertex stage buffer.
	{
		const TStrongObjectPtr<UMaterial> VertexTextureMaterial = BuildUniformTableDataVertexTextureTestMaterial();
		FTranslation Translation;
		UTEST_TRUE(TEXT("The vertex texture material translates"), Translation.TranslateOrError(*this, *VertexTextureMaterial));
		const FString All = Translation.TranslateToHLSL();
		UTEST_TRUE(TEXT("vertex stage texture"), All.Contains(UBVS + TEXT(".Texture2D_")));
	}

	return true;
}

// The table data bound to a function registers the parameters its code reads into a uniform expression set of its own,
// separate from the material's, even a parameter the root reads too.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialUniformTableDataBoundFunctionOwnsUniformsTest, "System.Engine.Materials.UniformTableData.BoundFunctionOwnsUniforms", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialUniformTableDataBoundFunctionOwnsUniformsTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialUniformTableDataTests;

	const FBoundTestBuildFunction ReadGain = [](FMaterialEmitter& Em)
	{
		const FValueRef Gain = ScaleByTexCoord(Em, Em.NamedPrimitiveUniform(TEXT("Gain"), Em.ConstantFloat(0.5f)));
		return Em.Vector4(Gain, Gain, Gain, Gain);
	};

	const TStrongObjectPtr<UMaterial> Material = NewTestMaterial(EMaterialTranslatorProfile::Standard);
	BuildBoundFunctionTestMaterial(*Material, ReadGain, ReadGain);

	FTranslation Translation{ TestShaderPlatform };
	UTEST_TRUE("The material translates", Translation.TranslateOrError(*this, *Material));

	FMaterialModuleData const& Data = FMaterialModuleData::Get(Translation.Module);
	UTEST_EQUAL("two table data", Data.GetAllUniformTableData().Num(), 2);
	FMaterialUniformTableData const& Bound = Data.GetAllUniformTableData()[1];
	UTEST_TRUE("bound function table data type", !Bound.IsRoot());
	UTEST_TRUE("root registers Gain", FTranslationTestHarness::HasNumericParameter(Data.CompilationOutput.UniformTable, EMaterialParameterType::Scalar, TEXT("Gain")));
	UTEST_TRUE("bound function registers Gain", FTranslationTestHarness::HasNumericParameter(Bound.GetUniformTable(), EMaterialParameterType::Scalar, TEXT("Gain")));
	UTEST_TRUE("distinct tables", &Bound.GetUniformTable() != &Data.CompilationOutput.UniformTable);
	UTEST_TRUE("one MIR table per table data", Translation.Module.GetNumUniformTables() == 2 && Bound.GetTable().IsValid() && !(Bound.GetTable() == Data.GetRootUniformTableData().GetTable()));
	UTEST_TRUE("bound function owns its textures", Bound.OwnedReferencedTextures.IsSet());
	return true;
}

// The table data bound to a function prints the reads of its uniforms in the body of the function, for every kind of read.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialUniformTableDataBoundFunctionLoweringTest, "System.Engine.Materials.UniformTableData.BoundFunctionLowering", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialUniformTableDataBoundFunctionLoweringTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialUniformTableDataTests;

	// The body reads a float4 parameter, a double3 parameter, a bool the preshader computes from a parameter, a half
	// marked parameter and a 2D texture parameter.
	const TStrongObjectPtr<UMaterial> Material = NewTestMaterial(EMaterialTranslatorProfile::Standard);
	BuildBoundFunctionTestMaterial(*Material, [](FMaterialEmitter& Em)
	{
		const FValueRef UV = Em.TexCoord(0);
		const FValueRef U = Em.Subscript(UV, 0);
		const FValueRef V = Em.Subscript(UV, 1);

		const FValueRef Tint = Em.NamedPrimitiveUniform(TEXT("FunctionTint"), Em.ConstantFloat4(FVector4f(1.0f, 0.5f, 0.25f, 1.0f)));
		const FValueRef Origin = Em.Swizzle(Em.NamedPrimitiveUniform(TEXT("FunctionOrigin"), Em.ConstantDouble4(FVector4d(1.0e6, 2.0, 3.0, 4.0))), MIR::FSwizzleMask::XYZ());
		const FValueRef Gain = Em.NamedPrimitiveUniform(TEXT("FunctionGain"), Em.ConstantFloat(1.0f));
		const FValueRef Half = Em.NamedPrimitiveUniform(TEXT("FunctionHalf"), Em.ConstantFloat(0.25f));
		if (Half.IsValid())
		{
			Half->PrecisionFlags |= MIR::EPrecisionFlags::HalfRequested;
		}
		const FValueRef Albedo = Em.TextureUniform(TEXT("FunctionAlbedo"), GEngine->DefaultTexture, SAMPLERTYPE_Color);

		// The double is offset on the GPU, and the bool selects between values of the GPU.
		const FValueRef Offset = Em.Cast(Em.Add(Origin, Em.Cast(Em.Vector3(U, V, U), MIR::FType::MakeDoubleVector(3))), MIR::FType::MakeFloatVector(3));
		const FValueRef Selected = Em.Select(Em.GreaterThan(Gain, Em.ConstantFloat(0.5f)), U, V);
		const FValueRef Sample = Em.TextureSample(Albedo, UV, false, {});
		return Em.Add(Em.Multiply(Sample, Tint), Em.Vector4(Em.Subscript(Offset, 0), Em.Subscript(Offset, 1), Em.Multiply(Selected, Half), Em.Subscript(Offset, 2)));
	});

	FTranslation Translation{ TestShaderPlatform };
	FString Functions;
	if (!TranslateBoundFunctionTestMaterial(*this, Translation, *Material, Functions))
	{
		return false;
	}

	const int32 BodyStart = Functions.Find(TEXT("C1_F("), ESearchCase::CaseSensitive);
	const int32 BodyEnd = BodyStart == INDEX_NONE ? INDEX_NONE : Functions.Find(TEXT("return "), ESearchCase::CaseSensitive, ESearchDir::FromStart, BodyStart);
	UTEST_TRUE("the body is printed", BodyStart != INDEX_NONE && BodyEnd != INDEX_NONE);
	const FString BodyText = Functions.Mid(BodyStart, BodyEnd - BodyStart);

	UTEST_TRUE("inout context", Functions.Contains(TEXT("C1_F(inout FMaterialPixelParameters Parameters)")));
	UTEST_TRUE("numeric through TT_Load", Functions.Contains(TEXT("TT_Load(0)")));
	UTEST_TRUE("double through TT_Load", Functions.Contains(TEXT("MakeDFVector3(TT_Load(")));
	UTEST_TRUE("bool through TT_Load", Functions.Contains(TEXT("UnpackUniform_bool(asuint(TT_Load(")));
	UTEST_TRUE("texture", Functions.Contains(TEXT("TT_Texture2D(0)")) && Functions.Contains(TEXT("TT_Texture2DSampler(0)")));
	UTEST_FALSE("no material buffer read in the body", BodyText.Contains(MaterialTranslation::GetMaterialUBName(MIR::Stage_Compute)));
	UTEST_FALSE("no half region", Functions.Contains(TEXT("PreshaderHalf")) || Functions.Contains(TEXT("TT_LoadHalf")));
	return true;
}

// The externs the code of every table can read, such as the texture coordinates and the world position, are emitted again in a
// bound function, so the function does not read the values the root emitted.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialUniformTableDataPaletteWideReadsInBoundFunctionTest, "System.Engine.Materials.UniformTableData.PaletteWideReadsInBoundFunction", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialUniformTableDataPaletteWideReadsInBoundFunctionTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialUniformTableDataTests;

	const TStrongObjectPtr<UMaterial> Material = NewTestMaterial(EMaterialTranslatorProfile::Standard);
	BuildBoundFunctionTestMaterial(*Material, &BuildPaletteWideReads, &BuildPaletteWideReads);

	FTranslation Translation{ TestShaderPlatform };
	UTEST_TRUE("The material translates", Translation.TranslateOrError(*this, *Material));
	UTEST_EQUAL("two table data", FMaterialModuleData::Get(Translation.Module).GetAllUniformTableData().Num(), 2);
	return true;
}

// A bound function samples an external texture. Its row is in the external textures of the function table, and the
// texture and its sampler print through the table data.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialUniformTableDataExternalTextureInBoundFunctionTest, "System.Engine.Materials.UniformTableData.ExternalTextureInBoundFunction", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialUniformTableDataExternalTextureInBoundFunctionTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialUniformTableDataTests;

	const TStrongObjectPtr<UMaterial> Material = NewTestMaterial(EMaterialTranslatorProfile::Standard);
	BuildBoundFunctionTestMaterial(*Material, [](FMaterialEmitter& Em)
	{
		// No texture of the Engine module is external, so the default texture stands in for one with the sampler type it
		// validates against. The external texture type is what the function registers and prints.
		const FValueRef Texture = Em.TextureUniform(TEXT("FunctionExternal"), GEngine->DefaultTexture, MIR::FType::MakeTextureExternal(), SAMPLERTYPE_Color);
		return Em.TextureSampleLevel(Texture, Em.TexCoord(0), Em.ConstantFloat(0.0f), false, {});
	});

	FTranslation Translation{ TestShaderPlatform };
	FString Functions;
	if (!TranslateBoundFunctionTestMaterial(*this, Translation, *Material, Functions))
	{
		return false;
	}

	FMaterialModuleData const& Data = FMaterialModuleData::Get(Translation.Module);
	UTEST_EQUAL("two table data", Data.GetAllUniformTableData().Num(), 2);
	FMaterialUniformTable const& FunctionTable = Data.GetAllUniformTableData()[1].GetUniformTable();

	UTEST_EQUAL("bound function external texture", FunctionTable.ExternalTextureParameters.Num(), 1);
	UTEST_EQUAL("root external texture", Data.CompilationOutput.UniformTable.ExternalTextureParameters.Num(), 0);
	UTEST_TRUE("texture", Functions.Contains(TEXT("TT_ExternalTexture(0)")));
	UTEST_TRUE("sampler", Functions.Contains(TEXT("TT_ExternalTextureSampler(0)")));
	UTEST_FALSE("no material buffer read", Functions.Contains(MaterialTranslation::GetMaterialUBName(MIR::Stage_Compute)));
	return true;
}

// A bound function samples a sparse volume texture. Its texture and the two vectors the renderer packs for it are in the
// table of the function, the page table and physical textures print through the table data and the packed vectors
// through TT_Load.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialUniformTableDataSparseVolumeTextureInBoundFunctionTest, "System.Engine.Materials.UniformTableData.SparseVolumeTextureInBoundFunction", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialUniformTableDataSparseVolumeTextureInBoundFunctionTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialUniformTableDataTests;

	const TStrongObjectPtr<UStaticSparseVolumeTexture> Volume(NewObject<UStaticSparseVolumeTexture>(GetTransientPackage(), NAME_None, RF_Transient));
	UStaticSparseVolumeTexture* const VolumeTexture = Volume.Get();

	const TStrongObjectPtr<UMaterial> Material = NewTestMaterial(EMaterialTranslatorProfile::Standard);
	BuildBoundFunctionTestMaterial(*Material, [VolumeTexture](FMaterialEmitter& Em)
	{
		const FValueRef UV = Em.TexCoord(0);
		const FValueRef UVW = Em.Vector3(Em.Subscript(UV, 0), Em.Subscript(UV, 1), Em.Subscript(UV, 0));
		FMaterialEmitter::FTextureSampleMip Mip;
		Mip.Mode = TMVM_MipLevel;
		Mip.Value = Em.ConstantFloat(0.0f);
		return MaterialTranslation::EmitSparseVolumeTextureSample(Em, Em.TextureUniform(TEXT("FunctionVolume"), VolumeTexture, SAMPLERTYPE_LinearColor), UVW, Mip, 0, SSM_FromTextureAsset);
	});

	FTranslation Translation{ TestShaderPlatform };
	FString Functions;
	if (!TranslateBoundFunctionTestMaterial(*this, Translation, *Material, Functions))
	{
		return false;
	}

	FMaterialModuleData const& Data = FMaterialModuleData::Get(Translation.Module);
	UTEST_EQUAL("two table data", Data.GetAllUniformTableData().Num(), 2);
	FMaterialUniformTable const& FunctionTable = Data.GetAllUniformTableData()[1].GetUniformTable();

	int32 NumPackedVectors = 0;
	for (FMaterialUniformValueInfo const& Value : FunctionTable.UniformValues)
	{
		if (Value.Value == EMaterialUniformValue::SparseVolumeTexture)
		{
			++NumPackedVectors;
		}
	}

	UTEST_EQUAL("bound function texture", FunctionTable.TextureParameters[(uint32)EMaterialTextureParameterType::SparseVolume].Num(), 1);
	UTEST_EQUAL("root texture", Data.CompilationOutput.UniformTable.TextureParameters[(uint32)EMaterialTextureParameterType::SparseVolume].Num(), 0);
	UTEST_EQUAL("bound function packed vectors", NumPackedVectors, 2);
	UTEST_TRUE("page table", Functions.Contains(TEXT("TT_SVTPageTable(0)")));
	UTEST_TRUE("physical", Functions.Contains(TEXT("TT_SVTPhysicalA(0)")) && Functions.Contains(TEXT("TT_SVTPhysicalB(0)")) && Functions.Contains(TEXT("TT_SVTPhysicalSampler(0)")));
	UTEST_TRUE("packed vectors, int4s", Functions.Contains(TEXT("SparseVolumeTextureUnpackUniforms(asint(TT_Load(0)), asint(TT_Load(1)))")));
	UTEST_FALSE("no material buffer read", Functions.Contains(MaterialTranslation::GetMaterialUBName(MIR::Stage_Compute)));
	return true;
}

// The root and a bound function each sample a virtual texture with feedback. The function gets a VT stack of its own,
// prints its page tables and physical textures through the table data, and counts the feedback of its compute body.
// The compilation environment defines the page tables of the root stacks only.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialUniformTableDataVirtualTextureRootAndBoundFunctionTest, "System.Engine.Materials.UniformTableData.VirtualTextureRootAndBoundFunction", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialUniformTableDataVirtualTextureRootAndBoundFunctionTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialUniformTableDataTests;

	// A project without virtual texturing has nothing to test here.
	if (!UseVirtualTexturing(TestShaderPlatform))
	{
		AddInfo(TEXT("Skipped, virtual texturing is disabled."));
		return true;
	}

	const TStrongObjectPtr<UTexture2D> RootTexture = NewVirtualTestTexture();
	const TStrongObjectPtr<UTexture2D> FunctionTexture = NewVirtualTestTexture();
	UTexture2D* const RootTexturePtr = RootTexture.Get();
	UTexture2D* const FunctionTexturePtr = FunctionTexture.Get();

	const TStrongObjectPtr<UMaterial> Material = NewTestMaterial(EMaterialTranslatorProfile::Standard);
	BuildBoundFunctionTestMaterial(*Material,
		[FunctionTexturePtr](FMaterialEmitter& Em)
		{
			return SampleVirtualTextureLevel(Em, Em.TextureUniform(TEXT("FunctionVirtual"), FunctionTexturePtr, SAMPLERTYPE_VirtualColor));
		},
		[RootTexturePtr](FMaterialEmitter& Em)
		{
			return SampleVirtualTextureLevel(Em, Em.TextureUniform(TEXT("RootVirtual"), RootTexturePtr, SAMPLERTYPE_VirtualColor));
		});
	AddReferencedTexture(*Material, RootTexturePtr);

	FTranslation Translation{ TestShaderPlatform };
	FString Functions;
	if (!TranslateBoundFunctionTestMaterial(*this, Translation, *Material, Functions))
	{
		return false;
	}
	const FString All = JoinShaderParameters(Translation);

	FMaterialModuleData const& Data = FMaterialModuleData::Get(Translation.Module);
	UTEST_EQUAL("two table data", Data.GetAllUniformTableData().Num(), 2);
	FMaterialUniformTableData const& Bound = Data.GetAllUniformTableData()[1];

	// Each table data has its own stack 0 in its own table. The packed page table and physical uniforms are primitive
	// uniforms of the table, which the function reads through TT_Load.
	UTEST_EQUAL("root stack", Data.CompilationOutput.UniformTable.VTStacks.Num(), 1);
	UTEST_EQUAL("bound function stack", Bound.GetUniformTable().VTStacks.Num(), 1);
	UTEST_TRUE("root prints the page table of its table", All.Contains(FString(MaterialTranslation::GetMaterialUBName(MIR::Stage_Pixel)) + TEXT(".VirtualTexturePageTable0_0")));
	UTEST_TRUE("bound function page tables", Functions.Contains(TEXT("TT_VTPageTable0(0)")));
	UTEST_TRUE("bound function page table uniforms", Functions.Contains(TEXT("VTPageTableUniform_Unpack(")) && Functions.Contains(TEXT("TT_Load(")));
	UTEST_TRUE("bound function physical", Functions.Contains(TEXT("TT_VTPhysical(0)")));
	UTEST_FALSE("no packed uniform accessor", Functions.Contains(TEXT("TT_VTPackedUniform")) || Functions.Contains(TEXT("TT_VTPageTableUniform")));
	UTEST_EQUAL("root feedback", (int32)Data.CompilationOutput.NumVirtualTextureFeedbackRequests, 1);
	UTEST_EQUAL("bound function feedback, compute stage counted", Bound.NumVirtualTextureFeedbackRequests, 1);
	return true;
}

// A bound function reads a bindless texture collection and a virtual texture collection through the table data, and
// registers both into its own set.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialUniformTableDataTextureCollectionsInBoundFunctionTest, "System.Engine.Materials.UniformTableData.TextureCollectionsInBoundFunction", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialUniformTableDataTextureCollectionsInBoundFunctionTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialUniformTableDataTests;

	const TStrongObjectPtr<UTextureCollection> BindlessCollection(NewObject<UTextureCollection>(GetTransientPackage(), NAME_None, RF_Transient));
	const TStrongObjectPtr<UVirtualTextureCollection> VirtualCollection(NewObject<UVirtualTextureCollection>(GetTransientPackage(), NAME_None, RF_Transient));
	UTextureCollection* const BindlessCollectionPtr = BindlessCollection.Get();
	UTextureCollection* const VirtualCollectionPtr = VirtualCollection.Get();
	UTEST_TRUE("collection kinds", !BindlessCollectionPtr->IsVirtualCollection() && VirtualCollectionPtr->IsVirtualCollection());

	const TStrongObjectPtr<UMaterial> Material = NewTestMaterial(EMaterialTranslatorProfile::Standard);
	BuildBoundFunctionTestMaterial(*Material, [BindlessCollectionPtr, VirtualCollectionPtr](FMaterialEmitter& Em)
	{
		const FValueRef Count = ScaleByTexCoord(Em, Em.CastToFloat(Em.TextureCollectionCount(Em.TextureCollectionUniform(TEXT("FunctionBindless"), BindlessCollectionPtr)), 1));
		const FValueRef Member = Em.TextureFromCollection(Em.TextureCollectionUniform(TEXT("FunctionVirtual"), VirtualCollectionPtr), Em.ConstantInt(0), MIR::FType::MakeTexture2D());
		const FValueRef Sample = SampleVirtualTextureLevel(Em, Member, SSM_Wrap_WorldGroupSettings);
		return Em.Add(Sample, Em.Vector4(Count, Count, Count, Count));
	});

	FTranslation Translation{ TestShaderPlatform };
	FString Functions;
	if (!TranslateBoundFunctionTestMaterial(*this, Translation, *Material, Functions))
	{
		return false;
	}

	const int32 BodyStart = Functions.Find(TEXT("C1_F("), ESearchCase::CaseSensitive);
	const int32 BodyEnd = BodyStart == INDEX_NONE ? INDEX_NONE : Functions.Find(TEXT("return "), ESearchCase::CaseSensitive, ESearchDir::FromStart, BodyStart);
	UTEST_TRUE("the body is printed", BodyStart != INDEX_NONE && BodyEnd != INDEX_NONE);
	const FString BodyText = Functions.Mid(BodyStart, BodyEnd - BodyStart);

	// The virtual collection extern registers its collection when the externs are analyzed, before the bindless
	// collection uniform is registered, so the bindless collection is the second of the function.
	UTEST_TRUE("bindless collection", Functions.Contains(TEXT("TT_TextureCollection(")));
	UTEST_TRUE("virtual collection", Functions.Contains(TEXT("TT_VTCollection(")));
	UTEST_TRUE("virtual collection page table", Functions.Contains(TEXT("TT_VTCollectionPageTable(")));
	UTEST_TRUE("virtual collection packed uniforms", BodyText.Contains(TEXT("GetIndirectVirtualTextureUniform(")) && BodyText.Contains(TEXT("TT_Load(")));
	UTEST_FALSE("no material buffer collection in the body", BodyText.Contains(FString(MaterialTranslation::GetMaterialUBName(MIR::Stage_Compute)) + TEXT(".TextureCollection")));

	FMaterialUniformTableData const& Bound = FMaterialModuleData::Get(Translation.Module).GetAllUniformTableData()[1];
	UTEST_EQUAL("the function table holds 2 collections", Bound.GetUniformTable().TextureCollectionParameters.Num(), 2);
	return true;
}

// The feedback of a VT stack sampled only in the compute stage is counted.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialUniformTableDataComputeFeedbackTest, "System.Engine.Materials.UniformTableData.ComputeFeedback", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialUniformTableDataComputeFeedbackTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialUniformTableDataTests;

	// A project without virtual texturing has nothing to test here.
	if (!UseVirtualTexturing(TestShaderPlatform))
	{
		AddInfo(TEXT("Skipped, virtual texturing is disabled."));
		return true;
	}

	const TStrongObjectPtr<UTexture2D> Texture = NewVirtualTestTexture();
	UTexture2D* const TexturePtr = Texture.Get();

	// A root table graph function built for the compute stage samples the texture, and only the compute stage calls it.
	const TStrongObjectPtr<UMaterial> Material = NewTestMaterial(EMaterialTranslatorProfile::Standard);
	FTranslationTestHarness::AddTestOutput(*Material, [TexturePtr](FMaterialEmitter& Em)
	{
		const MIR::FType Float4 = MIR::FType::MakeFloatVector(4);

		MIR::FFunctionGraphDesc Desc;
		Desc.Name = TEXTVIEW("C");
		Desc.ReturnType = Float4;
		Desc.BodyStage = MIR::Stage_Compute;
		Desc.PushInputOnlyParameter(FName(TEXT("Scale")), MIR::FType::MakeFloatScalar());

		MIR::FFunction* Function = Em.BeginFunctionGraph(Desc);
		if (!Function)
		{
			return;
		}
		const FValueRef Sample = SampleVirtualTextureLevel(Em, Em.TextureUniform(TEXT("ComputeVirtual"), TexturePtr, SAMPLERTYPE_VirtualColor));
		(void)Em.EndFunctionGraph(Function, Sample);

		const FValueRef Zero = Em.ConstantZero(Float4);
		const FValueRef Call = Em.Call(Function, { Em.ConstantFloat(1.0f) });
		const FValueRef Outputs[] = { Em.StageSwitch(Float4, Zero, Zero, Call) };
		Em.SetCustomOutputs(TEXTVIEW("ComputeFeedbackTestOutput"), Outputs, EMaterialOutputFrequency::PerPixel);
	});
	AddReferencedTexture(*Material, TexturePtr);

	FTranslation Translation{ TestShaderPlatform };
	UTEST_TRUE("The material translates", Translation.TranslateOrError(*this, *Material));

	FMaterialModuleData const& Data = FMaterialModuleData::Get(Translation.Module);
	UTEST_EQUAL("one stack", Data.CompilationOutput.UniformTable.VTStacks.Num(), 1);
	UTEST_EQUAL("compute stage feedback is counted", (int32)Data.CompilationOutput.NumVirtualTextureFeedbackRequests, 1);
	UTEST_EQUAL("the root table data count", Data.GetRootUniformTableData().NumVirtualTextureFeedbackRequests, 1);
	return true;
}

// A bound function reads a parameter of the root, emitted before the function began.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialUniformTableDataBoundFunctionReadsRootParameterTest, "System.Engine.Materials.UniformTableData.BoundFunctionReadsRootParameter", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialUniformTableDataBoundFunctionReadsRootParameterTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialUniformTableDataTests;

	const TStrongObjectPtr<UMaterial> Material = NewTestMaterial(EMaterialTranslatorProfile::Standard);
	BuildCrossReadTestMaterial(*Material,
		[](FMaterialEmitter& Em) { return ReadScaledParameter(Em, TEXT("RootGain")); },
		[](FMaterialEmitter& Em, FValueRef InRootValue, FValueRef InX, FValueRef& OutLeaked) { return InRootValue; });

	FTranslation Translation{ TestShaderPlatform };
	UTEST_FALSE("The material fails to translate", Translation.Translate(*Material));
	UTEST_TRUE("The root parameter is read outside its table", Translation.HasError(TEXT("Uniform 'RootGain' is read by the code of two uniform tables.")));
	return true;
}

// The root reads a parameter of a bound function, emitted while the function was built. MIR reports it when the function
// reads it too, the frontend when only the root does: MIR allocates it in the root table, not the table of the function.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialUniformTableDataRootReadsBoundFunctionParameterTest, "System.Engine.Materials.UniformTableData.RootReadsBoundFunctionParameter", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialUniformTableDataRootReadsBoundFunctionParameterTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialUniformTableDataTests;

	for (const bool bBodyReads : { true, false })
	{
		const TStrongObjectPtr<UMaterial> Material = NewTestMaterial(EMaterialTranslatorProfile::Standard);
		BuildCrossReadTestMaterial(*Material,
			[](FMaterialEmitter& Em) { return Splat(Em, Em.Subscript(Em.TexCoord(0), 0)); },
			[bBodyReads](FMaterialEmitter& Em, FValueRef InRootValue, FValueRef InX, FValueRef& OutLeaked)
			{
				OutLeaked = ReadScaledParameter(Em, TEXT("FunctionGain"));
				return bBodyReads ? OutLeaked : InX;
			});

		FTranslation Translation{ TestShaderPlatform };
		UTEST_FALSE("The material fails to translate", Translation.Translate(*Material));
		if (bBodyReads)
		{
			UTEST_TRUE("Read by both, MIR reports the function parameter", Translation.HasError(TEXT("Uniform 'FunctionGain' is read by the code of two uniform tables.")));
		}
		else
		{
			UTEST_TRUE("Read by the root only, the frontend reports the function parameter", Translation.HasError(TEXT("Parameter 'FunctionGain' is read outside the code that declares it.")));
		}
	}
	return true;
}

// A value of the root combines a root parameter and a parameter of a bound function, in shader code and in the preshader.
// Only the function parameter is read outside its table.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialUniformTableDataMixedTablesTest, "System.Engine.Materials.UniformTableData.MixedTables", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialUniformTableDataMixedTablesTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialUniformTableDataTests;

	{
		const TStrongObjectPtr<UMaterial> Material = NewTestMaterial(EMaterialTranslatorProfile::Standard);
		BuildCrossReadTestMaterial(*Material,
			[](FMaterialEmitter& Em) { return ReadScaledParameter(Em, TEXT("RootGain")); },
			[](FMaterialEmitter& Em, FValueRef InRootValue, FValueRef InX, FValueRef& OutLeaked)
			{
				OutLeaked = ReadScaledParameter(Em, TEXT("FunctionGain"));
				return OutLeaked;
			});

		FTranslation Translation{ TestShaderPlatform };
		UTEST_FALSE("Shader code, the material fails to translate", Translation.Translate(*Material));
		UTEST_TRUE("Shader code, the function parameter is read outside its table", Translation.HasError(TEXT("Uniform 'FunctionGain' is read by the code of two uniform tables.")));
		UTEST_FALSE("Shader code, the root parameter is in its table", Translation.HasError(TEXT("'RootGain'")));
	}

	{
		const TStrongObjectPtr<UMaterial> Material = NewTestMaterial(EMaterialTranslatorProfile::Standard);
		BuildCrossReadTestMaterial(*Material,
			[](FMaterialEmitter& Em) { return Splat(Em, Em.NamedPrimitiveUniform(TEXT("RootGain"), Em.ConstantFloat(0.5f))); },
			[](FMaterialEmitter& Em, FValueRef InRootValue, FValueRef InX, FValueRef& OutLeaked)
			{
				OutLeaked = Splat(Em, Em.NamedPrimitiveUniform(TEXT("FunctionGain"), Em.ConstantFloat(0.5f)));
				return OutLeaked;
			});

		FTranslation Translation{ TestShaderPlatform };
		UTEST_FALSE("Preshader, the material fails to translate", Translation.Translate(*Material));
		UTEST_TRUE("Preshader, the function parameter is read outside its table", Translation.HasError(TEXT("Uniform 'FunctionGain' is read by the code of two uniform tables.")));
		UTEST_FALSE("Preshader, the root parameter is in its table", Translation.HasError(TEXT("'RootGain'")));
		UTEST_FALSE("Preshader, no value mixes the tables", Translation.HasError(TEXT("different uniform tables")));
	}
	return true;
}

// A bound function reads the value of an extern emitted in the root, which reads uniforms of the root when analyzed.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialUniformTableDataBoundFunctionReadsRootExternTest, "System.Engine.Materials.UniformTableData.BoundFunctionReadsRootExtern", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialUniformTableDataBoundFunctionReadsRootExternTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialUniformTableDataTests;

	const TStrongObjectPtr<UMaterial> Material = NewTestMaterial(EMaterialTranslatorProfile::Standard);
	BuildCrossReadTestMaterial(*Material,
		[](FMaterialEmitter& Em) { return Em.Extern<FTableUniformReadTestExtern>({}); },
		[](FMaterialEmitter& Em, FValueRef InRootValue, FValueRef InX, FValueRef& OutLeaked) { return InRootValue; });

	FTranslation Translation{ TestShaderPlatform };
	UTEST_FALSE("The material fails to translate", Translation.Translate(*Material));
	UTEST_TRUE("The extern reads outside its table", Translation.HasError(TEXT("A uniform is read by the code of two uniform tables.")));
	return true;
}

// The root and a bound function each read a parameter of their own table, the same name in both.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialUniformTableDataReadsInTableTest, "System.Engine.Materials.UniformTableData.ReadsInTable", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialUniformTableDataReadsInTableTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialUniformTableDataTests;

	const TStrongObjectPtr<UMaterial> Material = NewTestMaterial(EMaterialTranslatorProfile::Standard);
	BuildCrossReadTestMaterial(*Material,
		[](FMaterialEmitter& Em) { return ReadScaledParameter(Em, TEXT("Gain")); },
		[](FMaterialEmitter& Em, FValueRef InRootValue, FValueRef InX, FValueRef& OutLeaked) { return ReadScaledParameter(Em, TEXT("Gain")); });

	FTranslation Translation{ TestShaderPlatform };
	UTEST_TRUE("The material translates", Translation.TranslateOrError(*this, *Material));
	return true;
}

// The root passes a value computed from a root parameter to a bound function as an argument, which the function combines
// with a parameter of its own.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialUniformTableDataArgumentCrossesTablesTest, "System.Engine.Materials.UniformTableData.ArgumentCrossesTables", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialUniformTableDataArgumentCrossesTablesTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialUniformTableDataTests;

	const TStrongObjectPtr<UMaterial> Material = NewTestMaterial(EMaterialTranslatorProfile::Standard);
	BuildCrossReadTestMaterial(*Material,
		[](FMaterialEmitter& Em) { return ReadScaledParameter(Em, TEXT("RootGain")); },
		[](FMaterialEmitter& Em, FValueRef InRootValue, FValueRef InX, FValueRef& OutLeaked)
		{
			return Em.Multiply(InX, Splat(Em, Em.NamedPrimitiveUniform(TEXT("FunctionGain"), Em.ConstantFloat(0.5f))));
		});

	FTranslation Translation{ TestShaderPlatform };
	UTEST_TRUE("The material translates", Translation.TranslateOrError(*this, *Material));
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
