// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The translation of virtual textures (streamed, runtime, mesh paint and collections), sparse volume textures and material
// cache fields without Engine, as a cooker without it runs it.

#if WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR

#include "Engine/Texture2D.h"
#include "HAL/IConsoleManager.h"
#include "MaterialCachedData.h"
#include "MaterialParameterExpressionTestTypes.h"
#include "MaterialTranslationTestHelpers.h"
#include "Materials/MaterialExpressionAppendVector.h"
#include "Materials/MaterialExpressionComponentMask.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionConstant2Vector.h"
#include "Materials/MaterialExpressionLoop.h"
#include "Materials/MaterialExpressionMeshPaintTextureObject.h"
#include "Materials/MaterialExpressionRuntimeVirtualTextureSample.h"
#include "Materials/MaterialExpressionShaderStageSwitch.h"
#include "Materials/MaterialExpressionSparseVolumeTextureObject.h"
#include "Materials/MaterialExpressionSparseVolumeTextureSample.h"
#include "Materials/MaterialExpressionTextureCoordinate.h"
#include "Materials/MaterialExpressionTextureObject.h"
#include "Materials/MaterialExpressionTextureObjectFromCollection.h"
#include "Materials/MaterialExpressionTextureSample.h"
#include "Materials/Translation/MaterialTextureKindTranslation.h"
#include "RHIShaderPlatform.h"
#include "RenderUtils.h"
#include "SparseVolumeTexture/SparseVolumeTexture.h"
#include "TestHarness.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "VT/RuntimeVirtualTexture.h"

namespace UE::MaterialBuild::Tests::Translation
{

namespace
{
	// Turns virtual texturing on or off for the shader platform the tests translate for, and puts the setting back after.
	struct FVirtualTexturingScope
	{
		IConsoleVariable* Variable = IConsoleManager::Get().FindConsoleVariable(TEXT("r.VirtualTextures"));
		int32 SavedValue = 0;
		EConsoleVariableFlags SavedSetBy = ECVF_SetByConstructor;

		explicit FVirtualTexturingScope(bool bEnabled)
		{
			REQUIRE(Variable);
			SavedValue = Variable->GetInt();
			SavedSetBy = EConsoleVariableFlags(Variable->GetFlags() & ECVF_SetByMask);
			// A value set above code priority, e.g. from the command line, only yields to a value set at its own priority.
			Variable->Set(bEnabled ? 1 : 0, EConsoleVariableFlags(FMath::Max<uint32>(SavedSetBy, ECVF_SetByCode)));
		}

		~FVirtualTexturingScope()
		{
			if (SavedSetBy < ECVF_SetByCode)
			{
				Variable->Unset(ECVF_SetByCode);
			}
			if (Variable->GetInt() != SavedValue || EConsoleVariableFlags(Variable->GetFlags() & ECVF_SetByMask) != SavedSetBy)
			{
				Variable->ClearFlags(ECVF_SetByMask);
				Variable->Set(SavedValue, SavedSetBy);
			}
		}

		UE_NONCOPYABLE(FVirtualTexturingScope);
	};

	// A sample of a new virtual texture, connected to an input of the material.
	void AddVirtualSample(UMaterial& Material, FExpressionInput& Input)
	{
		UTexture2D* Texture = NewObject<UTexture2D>(&Material);
		Texture->SRGB = true;
		Texture->VirtualTextureStreaming = true;
		UMaterialExpressionTextureSample* Sample = AddExpression<UMaterialExpressionTextureSample>(Material);
		Sample->Texture = Texture;
		Sample->SamplerType = SAMPLERTYPE_VirtualColor;
		Input.Connect(0, Sample);
	}

	UMaterialExpressionConstant2Vector* AddConstant2(UMaterial& Material, float X, float Y)
	{
		UMaterialExpressionConstant2Vector* Constant = AddExpression<UMaterialExpressionConstant2Vector>(Material);
		Constant->R = X;
		Constant->G = Y;
		return Constant;
	}

	// A sample of a new sparse volume texture at the first UV of the mesh, whose derivatives are known in the compute stage.
	UMaterialExpressionSparseVolumeTextureSample* AddSparseVolumeSample(UMaterial& Material)
	{
		UMaterialExpressionAppendVector* Coordinates = AddExpression<UMaterialExpressionAppendVector>(Material);
		Coordinates->A.Connect(0, AddExpression<UMaterialExpressionTextureCoordinate>(Material));
		Coordinates->B.Connect(0, AddExpression<UMaterialExpressionConstant>(Material));
		UMaterialExpressionSparseVolumeTextureSample* Sample = AddExpression<UMaterialExpressionSparseVolumeTextureSample>(Material);
		Sample->SparseVolumeTexture = NewObject<UStaticSparseVolumeTexture>(&Material);
		Sample->Coordinates.Connect(0, Coordinates);
		return Sample;
	}

	// The lines of the generated code that contain Text.
	TArray<FString> FindLines(const FString& Source, const TCHAR* Text)
	{
		TArray<FString> Lines;
		Source.ParseIntoArrayLines(Lines);
		return Lines.FilterByPredicate([Text](const FString& Line) { return Line.Contains(Text, ESearchCase::CaseSensitive); });
	}
}

// Catches a virtual texture sample that no longer translates without Engine, or that loses its stack, which the renderer
// binds the page table by.
TEST_CASE("MaterialBuild::VirtualTexture::A virtual texture sample reads its page table", "[MaterialBuild][VirtualTexture]")
{
	const FVirtualTexturingScope VirtualTexturing(true);
	REQUIRE(UseVirtualTexturing(SP_PCD3D_SM6));
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	AddVirtualSample(*Material, Material->GetEditorOnlyData()->BaseColor);

	const FTranslation Translation = Translate(*Material);
	INFO(Translation.AllErrors());
	REQUIRE(Translation.bSucceeded);
	CHECK(Translation.MaterialSource.Contains(TEXT("TextureLoadVirtualPageTable")));
	// The pixel and the compute stage look the page table up differently, each through its own stack.
	CHECK(Translation.UniformTable.VTStacks.Num() == 2);

	// Textures sampled at the same coordinates share the stacks.
	AddVirtualSample(*Material, Material->GetEditorOnlyData()->EmissiveColor);
	const FTranslation Shared = Translate(*Material);
	INFO(Shared.AllErrors());
	REQUIRE(Shared.bSucceeded);
	CHECK(Shared.UniformTable.VTStacks.Num() == 2);
}

// Catches a runtime virtual texture sample whose outputs are all constants although the platform has virtual texturing.
TEST_CASE("MaterialBuild::VirtualTexture::A runtime virtual texture sample reads the texture", "[MaterialBuild][VirtualTexture]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionRuntimeVirtualTextureSample* Sample = AddExpression<UMaterialExpressionRuntimeVirtualTextureSample>(*Material);
	Sample->VirtualTexture = NewObject<URuntimeVirtualTexture>(Material.Get());
	Sample->MaterialType = Sample->VirtualTexture->GetMaterialType();
	Material->GetEditorOnlyData()->BaseColor.Connect(0, Sample);

	{
		const FVirtualTexturingScope VirtualTexturing(true);
		const FTranslation Translation = Translate(*Material);
		INFO(Translation.AllErrors());
		REQUIRE(Translation.bSucceeded);
		CHECK(Translation.MaterialSource.Contains(TEXT("TextureLoadVirtualPageTable")));
		CHECK(Translation.UniformTable.VTStacks.Num() == 2);
	}
	{
		// A platform without virtual texturing can't read the texture, and says so.
		const FVirtualTexturingScope VirtualTexturing(false);
		const FTranslation Translation = Translate(*Material);
		INFO(Translation.AllErrors());
		CHECK_FALSE(Translation.bSucceeded);
		CHECK(Translation.HasError(TEXT("Virtual texturing not supported on platform")));
	}
}

// Catches a mesh paint texture read as another virtual texture: it has no uniform of its own, and is bound by the scene.
TEST_CASE("MaterialBuild::VirtualTexture::A mesh paint texture reads the texture of the primitive", "[MaterialBuild][VirtualTexture]")
{
	const FVirtualTexturingScope VirtualTexturing(true);
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionTextureSample* Sample = AddExpression<UMaterialExpressionTextureSample>(*Material);
	Sample->TextureObject.Connect(0, AddExpression<UMaterialExpressionMeshPaintTextureObject>(*Material));
	Sample->SamplerType = SAMPLERTYPE_VirtualColor;
	Sample->SamplerSource = SSM_Wrap_WorldGroupSettings;
	Material->GetEditorOnlyData()->BaseColor.Connect(0, Sample);

	const FTranslation Translation = Translate(*Material);
	INFO(Translation.AllErrors());
	REQUIRE(Translation.bSucceeded);
	CHECK(Translation.MaterialSource.Contains(TEXT("Scene.MeshPaint.PageTableTexture")));
	CHECK(Translation.MaterialSource.Contains(TEXT("Scene.MeshPaint.PhysicalTexture")));
}

// Catches a virtual texture collection translated as a bindless one, which reads other data.
TEST_CASE("MaterialBuild::VirtualTexture::A texture of a virtual collection is read through the collection", "[MaterialBuild][VirtualTexture]")
{
	const FVirtualTexturingScope VirtualTexturing(true);
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionTextureObjectFromCollection* Object = AddExpression<UMaterialExpressionTextureObjectFromCollection>(*Material);
	Object->TextureCollectionObject = NewObject<UMaterialBuildTestVirtualTextureCollection>(Material.Get());
	UMaterialExpressionTextureSample* Sample = AddExpression<UMaterialExpressionTextureSample>(*Material);
	Sample->TextureObject.Connect(0, Object);
	Sample->SamplerType = SAMPLERTYPE_VirtualColor;
	Sample->SamplerSource = SSM_Wrap_WorldGroupSettings;
	Material->GetEditorOnlyData()->BaseColor.Connect(0, Sample);

	const FTranslation Translation = Translate(*Material);
	INFO(Translation.AllErrors());
	REQUIRE(Translation.bSucceeded);
	CHECK(Translation.MaterialSource.Contains(TEXT("GetIndirectVirtualTextureUniform(")));
}

// Catches a sparse volume texture sample that no longer translates without Engine.
TEST_CASE("MaterialBuild::VirtualTexture::A sparse volume texture sample reads its page table", "[MaterialBuild][VirtualTexture]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionSparseVolumeTextureSample* Sample = AddExpression<UMaterialExpressionSparseVolumeTextureSample>(*Material);
	Sample->SparseVolumeTexture = NewObject<UStaticSparseVolumeTexture>(Material.Get());
	Material->GetEditorOnlyData()->Roughness.Connect(0, Sample);

	const FTranslation Translation = Translate(*Material);
	INFO(Translation.AllErrors());
	REQUIRE(Translation.bSucceeded);
	CHECK(Translation.MaterialSource.Contains(TEXT("SparseVolumeTextureSamplePageTable(")));
}

// Catches a biased sparse volume texture sample that ignores its bias in the compute stage, where DDX can be zero.
TEST_CASE("MaterialBuild::VirtualTexture::A biased sparse volume texture sample uses the known derivatives in the compute stage", "[MaterialBuild][VirtualTexture]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionSparseVolumeTextureSample* Sample = AddSparseVolumeSample(*Material);
	Sample->MipValueMode = TMVM_MipBias;
	Sample->ConstMipValue = 2;
	Material->GetEditorOnlyData()->Roughness.Connect(0, Sample);

	const FTranslation Translation = Translate(*Material);
	INFO(Translation.AllErrors());
	REQUIRE(Translation.bSucceeded);
	const TArray<FString> MipLevels = FindLines(Translation.MaterialSource, TEXT("SparseVolumeTextureCalculateMipLevel("));
	INFO(FString::Join(MipLevels, TEXT("\n")));
	// The pixel stage takes the derivatives of the neighboring pixels and the bias, the compute stage known derivatives.
	const auto UsesNeighbors = [](const FString& Line) { return Line.Contains(TEXT("DDX("), ESearchCase::CaseSensitive); };
	REQUIRE(MipLevels.Num() == 2);
	CHECK(UsesNeighbors(MipLevels[0]) != UsesNeighbors(MipLevels[1]));
}

// Catches a texture sampled at too sharp a mip in the compute stage, because its UV comes from a sparse volume texture sample
// whose derivatives are taken for zero.
TEST_CASE("MaterialBuild::VirtualTexture::A sparse volume texture sample has no known derivatives", "[MaterialBuild][VirtualTexture]")
{
	const auto CountGradientSamples = [](bool bSparseVolumeCoordinates)
	{
		const TStrongObjectPtr<UMaterial> Material = NewMaterial();
		UTexture2D* Texture = NewObject<UTexture2D>(Material.Get());
		Texture->SRGB = false;
		UMaterialExpressionTextureSample* Sample = AddExpression<UMaterialExpressionTextureSample>(*Material);
		Sample->Texture = Texture;
		Sample->SamplerType = SAMPLERTYPE_LinearColor;
		if (bSparseVolumeCoordinates)
		{
			UMaterialExpressionComponentMask* Mask = AddExpression<UMaterialExpressionComponentMask>(*Material);
			Mask->R = true;
			Mask->G = true;
			Mask->Input.Connect(0, AddSparseVolumeSample(*Material));
			Sample->Coordinates.Connect(0, Mask);
		}
		Material->GetEditorOnlyData()->BaseColor.Connect(0, Sample);

		const FTranslation Translation = Translate(*Material);
		INFO(Translation.AllErrors());
		REQUIRE(Translation.bSucceeded);
		return FindLines(Translation.MaterialSource, TEXT("Texture2DSampleGrad(")).Num();
	};
	// The compute stage samples with gradients only when it knows them.
	CHECK(CountGradientSamples(false) == CountGradientSamples(true) + 1);
}

// Catches a sparse volume texture sample that picks its mip from the neighboring pixels where these may not run the same code.
TEST_CASE("MaterialBuild::VirtualTexture::A sparse volume texture sample with an automatic mip is an error in a loop with an exit condition", "[MaterialBuild][VirtualTexture]")
{
	for (const ETextureMipValueMode Mode : { TMVM_None, TMVM_MipBias, TMVM_MipLevel })
	{
		const TStrongObjectPtr<UMaterial> Material = NewMaterial();
		UMaterialExpressionLoop* Loop = AddExpression<UMaterialExpressionLoop>(*Material);
		Loop->ConstCount = 4;
		UMaterialExpressionLoopIteration* Iteration = AddExpression<UMaterialExpressionLoopIteration>(*Material);
		Iteration->SetLoop(Loop);

		// Each iteration samples at the value of the one before.
		UMaterialExpressionComponentMask* Coordinates = AddExpression<UMaterialExpressionComponentMask>(*Material);
		Coordinates->R = true;
		Coordinates->G = true;
		Coordinates->B = true;
		Coordinates->Input.Connect(1, Iteration);
		UMaterialExpressionSparseVolumeTextureSample* Sample = AddSparseVolumeSample(*Material);
		Sample->Coordinates.Connect(0, Coordinates);
		Sample->MipValueMode = Mode;

		UMaterialExpressionComponentMask* Condition = AddExpression<UMaterialExpressionComponentMask>(*Material);
		Condition->R = true;
		Condition->Input.Connect(0, Sample);
		Loop->Next.Connect(0, Sample);
		Loop->Condition.Connect(0, Condition);
		Material->GetEditorOnlyData()->EmissiveColor.Connect(0, Loop);

		const FTranslation Translation = Translate(*Material);
		INFO(int32(Mode));
		INFO(Translation.AllErrors());
		const bool bUsesNeighbors = Mode != TMVM_MipLevel;
		CHECK(Translation.bSucceeded == !bUsesNeighbors);
		CHECK(Translation.HasError(TEXT("Screen-space derivatives")) == bUsesNeighbors);
	}
}

// Catches an assert when the texture depends on the shader stage.
TEST_CASE("MaterialBuild::VirtualTexture::A sparse volume texture can be chosen per shader stage", "[MaterialBuild][VirtualTexture]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	const auto AddTexture = [&Material]()
	{
		UMaterialExpressionSparseVolumeTextureObject* Object = AddExpression<UMaterialExpressionSparseVolumeTextureObject>(*Material);
		Object->SparseVolumeTexture = NewObject<UStaticSparseVolumeTexture>(Material.Get());
		return Object;
	};
	UMaterialExpressionSparseVolumeTextureObject* PixelTexture = AddTexture();
	UMaterialExpressionShaderStageSwitch* Switch = AddExpression<UMaterialExpressionShaderStageSwitch>(*Material);
	Switch->PixelShader.Connect(0, PixelTexture);
	Switch->VertexShader.Connect(0, AddTexture());
	UMaterialExpressionSparseVolumeTextureSample* Sample = AddSparseVolumeSample(*Material);
	Material->GetEditorOnlyData()->Roughness.Connect(0, Sample);

	// The pixel and the compute stage read the texture of the pixel shader input, as if it was connected without the switch.
	Sample->TextureObject.Connect(0, PixelTexture);
	const FTranslation Direct = Translate(*Material);
	INFO(Direct.AllErrors());
	REQUIRE(Direct.bSucceeded);
	Sample->TextureObject.Connect(0, Switch);
	const FTranslation Switched = Translate(*Material);
	INFO(Switched.AllErrors());
	REQUIRE(Switched.bSucceeded);
	const TCHAR* const PageTableRead = TEXT("SparseVolumeTextureSamplePageTable(");
	CHECK(FindLines(Direct.MaterialSource, PageTableRead).Num() > 0);
	CHECK(FindLines(Switched.MaterialSource, PageTableRead) == FindLines(Direct.MaterialSource, PageTableRead));
}

// Catches virtual texture samples with different gradients that share a stack: the shader then asks for the pages of both, but
// keeps only as many requests as it has stacks, and one of the textures can stay blurry.
TEST_CASE("MaterialBuild::VirtualTexture::Samples with different gradients have their own stacks", "[MaterialBuild][VirtualTexture]")
{
	const FVirtualTexturingScope VirtualTexturing(true);
	const auto CountStacks = [](float SecondGradient)
	{
		const TStrongObjectPtr<UMaterial> Material = NewMaterial();
		const auto AddSample = [&Material](FExpressionInput& Input, float Gradient)
		{
			AddVirtualSample(*Material, Input);
			UMaterialExpressionTextureSample* Sample = CastChecked<UMaterialExpressionTextureSample>(Input.Expression);
			Sample->MipValueMode = TMVM_Derivative;
			Sample->CoordinatesDX.Connect(0, AddConstant2(*Material, Gradient, 0.0f));
			Sample->CoordinatesDY.Connect(0, AddConstant2(*Material, 0.0f, Gradient));
		};
		AddSample(Material->GetEditorOnlyData()->BaseColor, 0.25f);
		AddSample(Material->GetEditorOnlyData()->EmissiveColor, SecondGradient);

		const FTranslation Translation = Translate(*Material);
		INFO(Translation.AllErrors());
		REQUIRE(Translation.bSucceeded);
		return Translation.UniformTable.VTStacks.Num();
	};
	CHECK(CountStacks(0.25f) == 1);
	CHECK(CountStacks(0.5f) == 2);
}

// Catches a fix of the translation that leaves the old shaders in the cache, and a key that compiles unaffected materials again.
TEST_CASE("MaterialBuild::VirtualTexture::Only the samples whose translation was fixed change the shader map key", "[MaterialBuild][VirtualTexture]")
{
	const auto IsKeyed = [](UMaterial& Material, const TCHAR* Path)
	{
		Material.UpdateCachedExpressionData();
		return Material.GetCachedExpressionData().EditorOnlyData->ExpressionIncludeFilePaths.Contains(Path);
	};
	const TCHAR* const SparseVolumePath = TEXT("/Engine/Private/SparseVolumeTexture/SparseVolumeTextureCommon.ush");
	const TCHAR* const VirtualPath = TEXT("/Engine/Private/VirtualTextureCommon.ush");
	{
		const TStrongObjectPtr<UMaterial> Material = NewMaterial();
		AddExpression<UMaterialExpressionSparseVolumeTextureObjectParameter>(*Material);
		CHECK_FALSE(IsKeyed(*Material, SparseVolumePath));
		AddSparseVolumeSample(*Material);
		CHECK(IsKeyed(*Material, SparseVolumePath));
	}
	{
		const TStrongObjectPtr<UMaterial> Material = NewMaterial();
		AddVirtualSample(*Material, Material->GetEditorOnlyData()->BaseColor);
		UMaterialExpressionTextureSample* Sample = CastChecked<UMaterialExpressionTextureSample>(Material->GetEditorOnlyData()->BaseColor.Expression);
		for (const ETextureMipValueMode Mode : { TMVM_None, TMVM_MipLevel, TMVM_MipBias, TMVM_Derivative })
		{
			Sample->MipValueMode = Mode;
			CHECK(IsKeyed(*Material, VirtualPath) == (Mode == TMVM_Derivative));
		}
		Sample->SamplerType = SAMPLERTYPE_Color;
		CHECK_FALSE(IsKeyed(*Material, VirtualPath));

		// The sampler type of a connected texture replaces the one of the sample.
		UMaterialExpressionTextureObject* Object = AddExpression<UMaterialExpressionTextureObject>(*Material);
		Object->SamplerType = SAMPLERTYPE_Color;
		Sample->TextureObject.Connect(0, Object);
		CHECK_FALSE(IsKeyed(*Material, VirtualPath));
		Object->SamplerType = SAMPLERTYPE_VirtualColor;
		CHECK(IsKeyed(*Material, VirtualPath));
	}
	{
		const TStrongObjectPtr<UMaterial> Material = NewMaterial();
		UMaterialExpressionRuntimeVirtualTextureSample* Sample = AddExpression<UMaterialExpressionRuntimeVirtualTextureSample>(*Material);
		for (const ERuntimeVirtualTextureMipValueMode Mode : { RVTMVM_None, RVTMVM_MipLevel, RVTMVM_MipBias, RVTMVM_DerivativeUV, RVTMVM_DerivativeWorld })
		{
			Sample->MipValueMode = Mode;
			CHECK(IsKeyed(*Material, VirtualPath) == (Mode == RVTMVM_DerivativeUV || Mode == RVTMVM_DerivativeWorld));
		}
	}
}

// The emitter and the expressions tell the kinds apart by these types, so each must come back as the value type it was made for.
TEST_CASE("MaterialBuild::VirtualTexture::Each texture kind has its own type", "[MaterialBuild][VirtualTexture]")
{
	const MaterialTranslation::ITextureKindTranslator& Translator = MaterialTranslation::GetTextureKindTranslator();
	const MIR::FType Virtual = Translator.GetType(MCT_TextureVirtual);
	const MIR::FType MeshPaint = Translator.GetType(MCT_TextureMeshPaint);
	const MIR::FType Field = Translator.GetType(MCT_MaterialCacheField);
	CHECK(Translator.GetMaterialValueType(Virtual) == MCT_TextureVirtual);
	CHECK(Translator.GetMaterialValueType(MeshPaint) == MCT_TextureMeshPaint);
	CHECK(MaterialTranslation::IsTextureKindTexture(Virtual));
	CHECK(MaterialTranslation::IsTextureKindTexture(MeshPaint));
	CHECK(Field.IsUserType());
	CHECK_FALSE(MaterialTranslation::IsTextureKindTexture(Field));
	CHECK_FALSE(MaterialTranslation::IsTextureKindCollection(Virtual));
	CHECK(Translator.GetMaterialValueType(NewObject<URuntimeVirtualTexture>(GetTransientPackage())) == MCT_TextureVirtual);
	CHECK(Translator.GetMaterialValueType(static_cast<const UObject*>(nullptr)) == MCT_Unknown);
}

} // namespace UE::MaterialBuild::Tests::Translation

#endif // WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR
