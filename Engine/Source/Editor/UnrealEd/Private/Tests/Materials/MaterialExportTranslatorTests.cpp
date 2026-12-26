// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "AssetCompilingManager.h"
#include "Engine/Texture.h"
#include "HAL/IConsoleManager.h"
#include "IMaterialBakingModule.h"
#include "Lightmass/Lightmass.h"
#include "Lightmass/LightmassRender.h"
#include "MaterialBakingStructures.h"
#include "MaterialDomain.h"
#include "MaterialExport.h"
#include "Materials/MaterialBuildData.h"
#include "Materials/MaterialInstanceConstantBuildData.h"
#include "MaterialShared.h"
#include "Materials/Material.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialExpressionAdd.h"
#include "Materials/MaterialExpressionAppendVector.h"
#include "Materials/MaterialExpressionCameraVectorWS.h"
#include "Materials/MaterialExpressionCollectionParameter.h"
#include "Materials/MaterialExpressionComponentMask.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionConstant3Vector.h"
#include "Materials/MaterialExpressionDistanceCullFade.h"
#include "Materials/MaterialExpressionFrac.h"
#include "Materials/MaterialExpressionGIReplace.h"
#include "Materials/MaterialExpressionLightmassReplace.h"
#include "Materials/MaterialExpressionMakeMaterialAttributes.h"
#include "Materials/MaterialExpressionMaterialProxyReplace.h"
#include "Materials/MaterialExpressionMultiply.h"
#include "Materials/MaterialExpressionParticleRandom.h"
#include "Materials/MaterialExpressionPixelNormalWS.h"
#include "Materials/MaterialExpressionScalarParameter.h"
#include "Materials/MaterialExpressionStaticBoolParameter.h"
#include "Materials/MaterialExpressionStaticSwitch.h"
#include "Materials/MaterialExpressionSubstrate.h"
#include "Materials/MaterialExpressionSubstrateEngineTypes.h"
#include "Materials/MaterialExpressionSubtract.h"
#include "Materials/MaterialExpressionTextureCoordinate.h"
#include "Materials/MaterialExpressionTextureSample.h"
#include "Materials/MaterialExpressionTime.h"
#include "Materials/MaterialExpressionTransform.h"
#include "Materials/MaterialExpressionVertexColor.h"
#include "Materials/MaterialExpressionVertexNormalWS.h"
#include "Materials/MaterialExpressionWorldPosition.h"
#include "Materials/MaterialInstanceConstant.h"
#include "Materials/MaterialParameterCollection.h"
#include "Modules/ModuleManager.h"
#include "RenderUtils.h"
#include "ShaderCompiler.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"

/**
 * Tests material exports with the new material translator (MIR): material bakes, used by HLODs and Merge Actors, and
 * Lightmass exports. Each case exports the same material compiled with MIR and with the legacy translator, and checks
 * the exported values match.
 *
 * Where MIR diverges from legacy on purpose, legacy exports a reference material instead, built with the values the
 * export substitutes. These cases also fail if the export falls back to the legacy translator.
 */
namespace MaterialExportTranslatorTests
{
	using FBuildMaterialFunction = void (*)(UMaterial& Material);

	// Differences allowed between the two translators, for float precision.
	constexpr int32 BakeChannelTolerance = 2;
	constexpr float LightmassChannelTolerance = 1.0f / 255.0f;

	constexpr int32 BakeSize = 32;

	static const FName TestScalarParameterName("TestScalar");

	struct FBakeCase
	{
		// Builds the material, identically for both translators.
		FBuildMaterialFunction BuildMaterial = nullptr;

		// Builds the material legacy exports instead, when MIR diverges from legacy on purpose.
		FBuildMaterialFunction BuildLegacyReference = nullptr;

		// Material properties baked.
		TArray<EMaterialProperty> Properties;

		bool bTangentSpaceNormal = false;
		EBlendMode BakeBlendMode = BLEND_Opaque;

		// Bakes a material instance overriding the material parameters instead of the material itself.
		bool bBakeMaterialInstance = false;

		bool bRequiresSubstrate = false;
	};

	struct FLightmassCase
	{
		// Builds the material, identically for both translators.
		FBuildMaterialFunction BuildMaterial = nullptr;

		// Builds the material legacy exports instead, when MIR diverges from legacy on purpose.
		FBuildMaterialFunction BuildLegacyReference = nullptr;

		bool bRequiresSubstrate = false;
	};

	// Material graph helpers.

	template<typename ExpressionType>
	static ExpressionType* AddExpression(UMaterial& Material)
	{
		ExpressionType* Expression = NewObject<ExpressionType>(&Material);
		Material.GetPartial<FMaterialBuildData>().GetExpressionCollection().AddExpression(Expression);
		Expression->Material = &Material;
		return Expression;
	}

	static UMaterialExpression* AddConstant(UMaterial& Material, float Value)
	{
		UMaterialExpressionConstant* Expression = AddExpression<UMaterialExpressionConstant>(Material);
		Expression->R = Value;
		return Expression;
	}

	static UMaterialExpression* AddConstant3(UMaterial& Material, const FLinearColor& Value)
	{
		UMaterialExpressionConstant3Vector* Expression = AddExpression<UMaterialExpressionConstant3Vector>(Material);
		Expression->Constant = Value;
		return Expression;
	}

	template<typename ExpressionType>
	static UMaterialExpression* AddBinary(UMaterial& Material, UMaterialExpression* A, UMaterialExpression* B)
	{
		ExpressionType* Expression = AddExpression<ExpressionType>(Material);
		Expression->A.Connect(0, A);
		Expression->B.Connect(0, B);
		return Expression;
	}

	static UMaterialExpression* AddMask(UMaterial& Material, UMaterialExpression* Input, bool bR, bool bG)
	{
		UMaterialExpressionComponentMask* Expression = AddExpression<UMaterialExpressionComponentMask>(Material);
		Expression->Input.Connect(0, Input);
		Expression->R = bR;
		Expression->G = bG;
		Expression->B = false;
		Expression->A = false;
		return Expression;
	}

	// Remaps a value from [-1, 1] to [0, 1].
	static UMaterialExpression* AddHalfRemap(UMaterial& Material, UMaterialExpression* Input)
	{
		UMaterialExpression* Half = AddConstant(Material, 0.5f);
		return AddBinary<UMaterialExpressionAdd>(Material, AddBinary<UMaterialExpressionMultiply>(Material, Input, Half), Half);
	}

	static UMaterialExpression* AddWorldPositionFrac(UMaterial& Material)
	{
		UMaterialExpressionFrac* Frac = AddExpression<UMaterialExpressionFrac>(Material);
		Frac->Input.Connect(0, AddBinary<UMaterialExpressionMultiply>(Material, AddExpression<UMaterialExpressionWorldPosition>(Material), AddConstant(Material, 0.01f)));
		return Frac;
	}

	// A normal varying with the texture coordinates.
	static UMaterialExpression* AddTexCoordNormal(UMaterial& Material, UMaterialExpression* TexCoord)
	{
		UMaterialExpression* CenteredTexCoord = AddBinary<UMaterialExpressionSubtract>(Material, TexCoord, AddConstant(Material, 0.5f));
		return AddBinary<UMaterialExpressionAppendVector>(Material, CenteredTexCoord, AddConstant(Material, 1.0f));
	}

	// Material bake cases.

	// Every opaque property, with values varying across the bake.
	static void BuildBakeOpaque(UMaterial& Material)
	{
		UMaterialEditorOnlyData& EditorOnly = *Material.GetEditorOnlyData();
		UMaterialExpression* TexCoord = AddExpression<UMaterialExpressionTextureCoordinate>(Material);
		UMaterialExpression* U = AddMask(Material, TexCoord, true, false);
		UMaterialExpression* V = AddMask(Material, TexCoord, false, true);
		EditorOnly.BaseColor.Connect(0, AddBinary<UMaterialExpressionAppendVector>(Material, TexCoord, AddConstant(Material, 0.5f)));
		EditorOnly.Metallic.Connect(0, U);
		EditorOnly.Specular.Connect(0, AddBinary<UMaterialExpressionMultiply>(Material, V, AddConstant(Material, 0.5f)));
		EditorOnly.Roughness.Connect(0, V);
		EditorOnly.EmissiveColor.Connect(0, AddBinary<UMaterialExpressionMultiply>(Material, TexCoord, AddConstant(Material, 2.0f)));
		EditorOnly.AmbientOcclusion.Connect(0, AddBinary<UMaterialExpressionMultiply>(Material, U, AddConstant(Material, 0.5f)));
		EditorOnly.Normal.Connect(0, AddTexCoordNormal(Material, TexCoord));
	}

	// Inputs the bake substitutes, as it renders the material without a scene.
	static void BuildBakeSubstitutedInputs(UMaterial& Material)
	{
		UMaterialEditorOnlyData& EditorOnly = *Material.GetEditorOnlyData();
		EditorOnly.BaseColor.Connect(0, AddWorldPositionFrac(Material));

		UMaterialExpression* CameraVector = AddExpression<UMaterialExpressionCameraVectorWS>(Material);
		UMaterialExpression* PixelNormal = AddExpression<UMaterialExpressionPixelNormalWS>(Material);
		EditorOnly.EmissiveColor.Connect(0, AddHalfRemap(Material, AddBinary<UMaterialExpressionAdd>(Material, CameraVector, PixelNormal)));

		// Output 1 is the red channel.
		EditorOnly.Metallic.Connect(1, AddExpression<UMaterialExpressionVertexColor>(Material));
		EditorOnly.Roughness.Connect(0, AddExpression<UMaterialExpressionDistanceCullFade>(Material));
		EditorOnly.AmbientOcclusion.Connect(0, AddBinary<UMaterialExpressionAdd>(Material, AddExpression<UMaterialExpressionParticleRandom>(Material), AddConstant(Material, 0.5f)));

		UMaterialExpressionMaterialProxyReplace* ProxyReplace = AddExpression<UMaterialExpressionMaterialProxyReplace>(Material);
		ProxyReplace->Realtime.Connect(0, AddConstant(Material, 0.1f));
		ProxyReplace->MaterialProxy.Connect(0, AddConstant(Material, 0.9f));
		EditorOnly.Specular.Connect(0, ProxyReplace);
	}

	// Connected properties inactive for the material, base color for unlit and opacity for opaque, bake their defaults.
	static void BuildBakeInactiveProperties(UMaterial& Material)
	{
		Material.SetShadingModel(MSM_Unlit);
		UMaterialEditorOnlyData& EditorOnly = *Material.GetEditorOnlyData();
		UMaterialExpression* TexCoord = AddExpression<UMaterialExpressionTextureCoordinate>(Material);
		EditorOnly.BaseColor.Connect(0, AddBinary<UMaterialExpressionAppendVector>(Material, TexCoord, AddConstant(Material, 0.5f)));
		EditorOnly.Opacity.Connect(0, AddMask(Material, TexCoord, true, false));
		EditorOnly.EmissiveColor.Connect(0, AddConstant3(Material, FLinearColor(0.1f, 0.2f, 0.3f)));
	}

	// A world space normal material, baked as is or converted to tangent space depending on the case.
	static void BuildBakeWorldSpaceNormal(UMaterial& Material)
	{
		Material.bTangentSpaceNormal = false;
		UMaterialEditorOnlyData& EditorOnly = *Material.GetEditorOnlyData();
		EditorOnly.Normal.Connect(0, AddConstant3(Material, FLinearColor(0.0f, 0.6f, 0.8f)));
		EditorOnly.Tangent.Connect(0, AddConstant3(Material, FLinearColor(0.8f, 0.6f, 0.0f)));
	}

	static void BuildBakeMaterialAttributes(UMaterial& Material)
	{
		Material.bUseMaterialAttributes = true;
		UMaterialExpression* TexCoord = AddExpression<UMaterialExpressionTextureCoordinate>(Material);

		UMaterialExpressionMakeMaterialAttributes* MakeAttributes = AddExpression<UMaterialExpressionMakeMaterialAttributes>(Material);
		MakeAttributes->BaseColor.Connect(0, AddBinary<UMaterialExpressionAppendVector>(Material, TexCoord, AddConstant(Material, 0.25f)));
		MakeAttributes->Roughness.Connect(0, AddMask(Material, TexCoord, true, false));
		MakeAttributes->Metallic.Connect(0, AddConstant(Material, 0.4f));
		MakeAttributes->EmissiveColor.Connect(0, AddConstant3(Material, FLinearColor(0.1f, 0.2f, 0.3f)));
		Material.GetEditorOnlyData()->MaterialAttributes.Connect(0, MakeAttributes);
	}

	static void BuildBakeTranslucent(UMaterial& Material)
	{
		Material.BlendMode = BLEND_Translucent;
		UMaterialEditorOnlyData& EditorOnly = *Material.GetEditorOnlyData();
		UMaterialExpression* TexCoord = AddExpression<UMaterialExpressionTextureCoordinate>(Material);
		EditorOnly.BaseColor.Connect(0, AddConstant3(Material, FLinearColor(0.3f, 0.6f, 0.9f)));
		EditorOnly.Opacity.Connect(0, AddMask(Material, TexCoord, true, false));
	}

	static void BuildBakeMasked(UMaterial& Material)
	{
		Material.BlendMode = BLEND_Masked;
		UMaterialEditorOnlyData& EditorOnly = *Material.GetEditorOnlyData();
		UMaterialExpression* TexCoord = AddExpression<UMaterialExpressionTextureCoordinate>(Material);
		EditorOnly.BaseColor.Connect(0, AddConstant3(Material, FLinearColor(0.9f, 0.6f, 0.3f)));
		EditorOnly.OpacityMask.Connect(0, AddMask(Material, TexCoord, false, true));
	}

	// Bakes render decals as surfaces.
	static void BuildBakeDecal(UMaterial& Material)
	{
		Material.MaterialDomain = MD_DeferredDecal;
		Material.BlendMode = BLEND_Translucent;
		UMaterialEditorOnlyData& EditorOnly = *Material.GetEditorOnlyData();
		UMaterialExpression* TexCoord = AddExpression<UMaterialExpressionTextureCoordinate>(Material);
		EditorOnly.BaseColor.Connect(0, AddBinary<UMaterialExpressionAppendVector>(Material, TexCoord, AddConstant(Material, 0.75f)));
		EditorOnly.Roughness.Connect(0, AddConstant(Material, 0.6f));
		EditorOnly.Opacity.Connect(0, AddMask(Material, TexCoord, false, true));
	}

	// Bakes read parameter collection defaults, as there is no scene to read the collection from.
	static void BuildBakeParameterCollection(UMaterial& Material)
	{
		// Kept alive by the expressions referencing it.
		UMaterialParameterCollection* Collection = NewObject<UMaterialParameterCollection>(GetTransientPackage(), NAME_None, RF_Transient);
		FCollectionScalarParameter& ScalarParameter = Collection->ScalarParameters.AddDefaulted_GetRef();
		ScalarParameter.ParameterName = FName("TestCollectionScalar");
		ScalarParameter.DefaultValue = 0.42f;
		FCollectionVectorParameter& VectorParameter = Collection->VectorParameters.AddDefaulted_GetRef();
		VectorParameter.ParameterName = FName("TestCollectionVector");
		VectorParameter.DefaultValue = FLinearColor(0.1f, 0.3f, 0.7f, 1.0f);
		Collection->PostEditChange();

		UMaterialEditorOnlyData& EditorOnly = *Material.GetEditorOnlyData();

		UMaterialExpressionCollectionParameter* Scalar = AddExpression<UMaterialExpressionCollectionParameter>(Material);
		Scalar->Collection = Collection;
		Scalar->ParameterName = ScalarParameter.ParameterName;
		Scalar->ParameterId = ScalarParameter.Id;
		EditorOnly.Metallic.Connect(0, Scalar);

		UMaterialExpressionCollectionParameter* Vector = AddExpression<UMaterialExpressionCollectionParameter>(Material);
		Vector->Collection = Collection;
		Vector->ParameterName = VectorParameter.ParameterName;
		Vector->ParameterId = VectorParameter.Id;
		EditorOnly.BaseColor.Connect(0, Vector);
	}

	// Baked through a material instance overriding the parameter.
	static void BuildBakeScalarParameter(UMaterial& Material)
	{
		UMaterialExpressionScalarParameter* Parameter = AddExpression<UMaterialExpressionScalarParameter>(Material);
		Parameter->ParameterName = TestScalarParameterName;
		Parameter->DefaultValue = 0.2f;
		Parameter->UpdateParameterGuid(true, false);

		UMaterialEditorOnlyData& EditorOnly = *Material.GetEditorOnlyData();
		EditorOnly.Roughness.Connect(0, Parameter);
		EditorOnly.BaseColor.Connect(0, AddBinary<UMaterialExpressionMultiply>(Material, AddConstant3(Material, FLinearColor(1.0f, 0.5f, 0.25f)), Parameter));
	}

	static void BuildBakeSubstrateSlab(UMaterial& Material)
	{
		UMaterialExpression* TexCoord = AddExpression<UMaterialExpressionTextureCoordinate>(Material);
		UMaterialExpressionSubstrateSlabBSDF* Slab = AddExpression<UMaterialExpressionSubstrateSlabBSDF>(Material);
		Slab->DiffuseAlbedo.Connect(0, AddBinary<UMaterialExpressionAppendVector>(Material, TexCoord, AddConstant(Material, 0.5f)));
		Slab->F0.Connect(0, AddConstant3(Material, FLinearColor(0.6f, 0.5f, 0.4f)));
		Slab->Roughness.Connect(0, AddMask(Material, TexCoord, true, false));
		Slab->EmissiveColor.Connect(0, AddConstant3(Material, FLinearColor(0.2f, 0.1f, 0.05f)));
		Slab->Normal.Connect(0, AddTexCoordNormal(Material, TexCoord));
		Material.GetEditorOnlyData()->FrontMaterial.Connect(0, Slab);
	}

	// Inputs the bake substitutes, inside a Substrate front material. Legacy does not substitute them there, so its
	// reference uses the substituted values directly.
	static void BuildBakeSubstrateSlabSubstitutedInputsGraph(UMaterial& Material, bool bLegacyReference)
	{
		UMaterialExpression* TexCoord = AddExpression<UMaterialExpressionTextureCoordinate>(Material);
		UMaterialExpressionSubstrateSlabBSDF* Slab = AddExpression<UMaterialExpressionSubstrateSlabBSDF>(Material);

		UMaterialExpression* ParticleRandom = bLegacyReference ? AddConstant(Material, 0.0f) : AddExpression<UMaterialExpressionParticleRandom>(Material);
		Slab->DiffuseAlbedo.Connect(0, AddBinary<UMaterialExpressionAppendVector>(Material, TexCoord, AddBinary<UMaterialExpressionAdd>(Material, ParticleRandom, AddConstant(Material, 0.5f))));

		UMaterialExpression* ProxyValue = AddConstant3(Material, FLinearColor(0.6f, 0.5f, 0.4f));
		if (bLegacyReference)
		{
			Slab->F0.Connect(0, ProxyValue);
		}
		else
		{
			UMaterialExpressionMaterialProxyReplace* ProxyReplace = AddExpression<UMaterialExpressionMaterialProxyReplace>(Material);
			ProxyReplace->Realtime.Connect(0, AddConstant3(Material, FLinearColor(0.04f, 0.04f, 0.04f)));
			ProxyReplace->MaterialProxy.Connect(0, ProxyValue);
			Slab->F0.Connect(0, ProxyReplace);
		}

		Slab->Roughness.Connect(0, bLegacyReference ? AddConstant(Material, 1.0f) : AddExpression<UMaterialExpressionDistanceCullFade>(Material));

		// Bakes substitute the camera vector with the vertex normal.
		UMaterialExpression* CameraVector = bLegacyReference
			? static_cast<UMaterialExpression*>(AddExpression<UMaterialExpressionVertexNormalWS>(Material))
			: AddExpression<UMaterialExpressionCameraVectorWS>(Material);
		Slab->EmissiveColor.Connect(0, AddHalfRemap(Material, CameraVector));

		Material.GetEditorOnlyData()->FrontMaterial.Connect(0, Slab);
	}

	static void BuildBakeSubstrateSlabSubstitutedInputs(UMaterial& Material)
	{
		BuildBakeSubstrateSlabSubstitutedInputsGraph(Material, false);
	}

	static void BuildBakeSubstrateSlabSubstitutedInputsReference(UMaterial& Material)
	{
		BuildBakeSubstrateSlabSubstitutedInputsGraph(Material, true);
	}

	static const TMap<FString, FBakeCase>& GetBakeCases()
	{
		static const TArray<EMaterialProperty> OpaqueProperties = { MP_BaseColor, MP_Metallic, MP_Specular, MP_Roughness, MP_Normal, MP_EmissiveColor, MP_AmbientOcclusion };
		static const TArray<EMaterialProperty> WorldSpaceNormalProperties = { MP_Normal, MP_Tangent };

		static const TMap<FString, FBakeCase> BakeCases =
		{
			{ TEXT("Opaque"),						{ .BuildMaterial = &BuildBakeOpaque, .Properties = OpaqueProperties } },
			{ TEXT("SubstitutedInputs"),			{ .BuildMaterial = &BuildBakeSubstitutedInputs, .Properties = OpaqueProperties } },
			{ TEXT("InactiveProperties"),			{ .BuildMaterial = &BuildBakeInactiveProperties, .Properties = { MP_BaseColor, MP_Opacity, MP_EmissiveColor } } },
			{ TEXT("WorldSpaceNormal"),				{ .BuildMaterial = &BuildBakeWorldSpaceNormal, .Properties = WorldSpaceNormalProperties } },
			{ TEXT("WorldSpaceNormalToTangentSpace"),{ .BuildMaterial = &BuildBakeWorldSpaceNormal, .Properties = WorldSpaceNormalProperties, .bTangentSpaceNormal = true } },
			{ TEXT("MaterialAttributes"),			{ .BuildMaterial = &BuildBakeMaterialAttributes, .Properties = OpaqueProperties } },
			{ TEXT("Translucent"),					{ .BuildMaterial = &BuildBakeTranslucent, .Properties = { MP_BaseColor, MP_Opacity }, .BakeBlendMode = BLEND_Translucent } },
			{ TEXT("Masked"),						{ .BuildMaterial = &BuildBakeMasked, .Properties = { MP_BaseColor, MP_OpacityMask } } },
			{ TEXT("Decal"),						{ .BuildMaterial = &BuildBakeDecal, .Properties = { MP_BaseColor, MP_Roughness, MP_Normal, MP_Opacity } } },
			{ TEXT("ParameterCollection"),			{ .BuildMaterial = &BuildBakeParameterCollection, .Properties = { MP_BaseColor, MP_Metallic } } },
			{ TEXT("MaterialInstance"),				{ .BuildMaterial = &BuildBakeScalarParameter, .Properties = { MP_BaseColor, MP_Roughness }, .bBakeMaterialInstance = true } },
			{ TEXT("SubstrateSlab"),				{ .BuildMaterial = &BuildBakeSubstrateSlab, .Properties = OpaqueProperties, .bRequiresSubstrate = true } },
			{ TEXT("SubstrateSlabSubstitutedInputs"),
				{
					.BuildMaterial = &BuildBakeSubstrateSlabSubstitutedInputs,
					.BuildLegacyReference = &BuildBakeSubstrateSlabSubstitutedInputsReference,
					.Properties = OpaqueProperties,
					.bRequiresSubstrate = true,
				}
			},
		};
		return BakeCases;
	}

	// Lightmass cases.

	static void BuildLightmassOpaque(UMaterial& Material)
	{
		UMaterialEditorOnlyData& EditorOnly = *Material.GetEditorOnlyData();
		UMaterialExpression* TexCoord = AddExpression<UMaterialExpressionTextureCoordinate>(Material);
		EditorOnly.BaseColor.Connect(0, AddBinary<UMaterialExpressionAppendVector>(Material, TexCoord, AddConstant(Material, 0.5f)));
		EditorOnly.EmissiveColor.Connect(0, AddBinary<UMaterialExpressionMultiply>(Material, TexCoord, AddConstant(Material, 2.0f)));
		EditorOnly.Normal.Connect(0, AddTexCoordNormal(Material, TexCoord));
	}

	// Inputs Lightmass substitutes, as it renders the material without a scene.
	static void BuildLightmassSubstitutedInputs(UMaterial& Material)
	{
		UMaterialEditorOnlyData& EditorOnly = *Material.GetEditorOnlyData();
		UMaterialExpression* TexCoord = AddExpression<UMaterialExpressionTextureCoordinate>(Material);

		UMaterialExpressionLightmassReplace* LightmassReplace = AddExpression<UMaterialExpressionLightmassReplace>(Material);
		LightmassReplace->Realtime.Connect(0, AddConstant3(Material, FLinearColor(1.0f, 0.0f, 0.0f)));
		LightmassReplace->Lightmass.Connect(0, AddBinary<UMaterialExpressionMultiply>(Material,
			AddExpression<UMaterialExpressionVertexColor>(Material),
			AddBinary<UMaterialExpressionAppendVector>(Material, TexCoord, AddConstant(Material, 0.5f))));
		EditorOnly.BaseColor.Connect(0, LightmassReplace);

		UMaterialExpression* CameraVector = AddExpression<UMaterialExpressionCameraVectorWS>(Material);
		UMaterialExpression* Time = AddExpression<UMaterialExpressionTime>(Material);
		UMaterialExpression* SceneDependent = AddBinary<UMaterialExpressionAdd>(Material,
			AddBinary<UMaterialExpressionAdd>(Material, AddWorldPositionFrac(Material), CameraVector), Time);

		UMaterialExpressionGIReplace* GIReplace = AddExpression<UMaterialExpressionGIReplace>(Material);
		GIReplace->Default.Connect(0, SceneDependent);
		GIReplace->StaticIndirect.Connect(0, AddBinary<UMaterialExpressionAdd>(Material, SceneDependent, AddConstant(Material, 0.25f)));
		EditorOnly.EmissiveColor.Connect(0, GIReplace);

		UMaterialExpressionTransform* Transform = AddExpression<UMaterialExpressionTransform>(Material);
		Transform->Input.Connect(0, AddConstant3(Material, FLinearColor(0.2f, 0.3f, 0.9f)));
		EditorOnly.Normal.Connect(0, Transform);
	}

	static void BuildLightmassTranslucent(UMaterial& Material)
	{
		Material.BlendMode = BLEND_Translucent;
		UMaterialEditorOnlyData& EditorOnly = *Material.GetEditorOnlyData();
		UMaterialExpression* TexCoord = AddExpression<UMaterialExpressionTextureCoordinate>(Material);
		EditorOnly.BaseColor.Connect(0, AddConstant3(Material, FLinearColor(0.3f, 0.6f, 0.9f)));
		EditorOnly.EmissiveColor.Connect(0, AddConstant3(Material, FLinearColor(0.1f, 0.2f, 0.3f)));
		EditorOnly.Opacity.Connect(0, AddMask(Material, TexCoord, true, false));
	}

	static void BuildLightmassMasked(UMaterial& Material)
	{
		Material.BlendMode = BLEND_Masked;
		UMaterialEditorOnlyData& EditorOnly = *Material.GetEditorOnlyData();
		UMaterialExpression* TexCoord = AddExpression<UMaterialExpressionTextureCoordinate>(Material);
		EditorOnly.BaseColor.Connect(0, AddConstant3(Material, FLinearColor(0.9f, 0.6f, 0.3f)));
		EditorOnly.OpacityMask.Connect(0, AddMask(Material, TexCoord, false, true));
	}

	static void BuildLightmassModulate(UMaterial& Material)
	{
		Material.BlendMode = BLEND_Modulate;
		Material.SetShadingModel(MSM_Unlit);
		UMaterialExpression* TexCoord = AddExpression<UMaterialExpressionTextureCoordinate>(Material);
		Material.GetEditorOnlyData()->EmissiveColor.Connect(0, AddBinary<UMaterialExpressionAppendVector>(Material, TexCoord, AddConstant(Material, 0.75f)));
	}

	// A texture selected by a static switch, both nodes checking the type of their inputs.
	static void BuildLightmassTextureSwitch(UMaterial& Material, bool bDynamicBranch)
	{
		UMaterialExpressionTextureSample* Sample = AddExpression<UMaterialExpressionTextureSample>(Material);
		Sample->Texture = LoadObject<UTexture>(nullptr, TEXT("/Engine/EngineMaterials/DefaultDiffuse.DefaultDiffuse"));
		Sample->AutoSetSampleType();
		Sample->Coordinates.Connect(0, AddExpression<UMaterialExpressionTextureCoordinate>(Material));

		UMaterialExpressionStaticBoolParameter* Bool = AddExpression<UMaterialExpressionStaticBoolParameter>(Material);
		Bool->ParameterName = FName("TestBool");
		Bool->DefaultValue = 1;
		Bool->DynamicBranch = bDynamicBranch ? 1 : 0;
		Bool->UpdateParameterGuid(true, false);

		UMaterialExpressionStaticSwitch* Switch = AddExpression<UMaterialExpressionStaticSwitch>(Material);
		Switch->Value.Connect(0, Bool);
		Switch->A.Connect(0, Sample);
		Switch->B.Connect(0, AddConstant3(Material, FLinearColor(1.0f, 0.0f, 1.0f)));

		UMaterialEditorOnlyData& EditorOnly = *Material.GetEditorOnlyData();
		EditorOnly.BaseColor.Connect(0, Switch);
		EditorOnly.EmissiveColor.Connect(0, AddBinary<UMaterialExpressionMultiply>(Material, Sample, AddConstant(Material, 0.5f)));
	}

	static void BuildLightmassTextureStaticSwitch(UMaterial& Material)
	{
		BuildLightmassTextureSwitch(Material, false);
	}

	// The legacy Lightmass compiler reports a dynamic branch as an unknown type and exports black, so its reference uses
	// a static branch, which selects the same input.
	static void BuildLightmassTextureDynamicSwitch(UMaterial& Material)
	{
		BuildLightmassTextureSwitch(Material, true);
	}

	static void BuildLightmassSubstrateSlab(UMaterial& Material)
	{
		UMaterialExpression* TexCoord = AddExpression<UMaterialExpressionTextureCoordinate>(Material);
		UMaterialExpressionSubstrateSlabBSDF* Slab = AddExpression<UMaterialExpressionSubstrateSlabBSDF>(Material);
		Slab->DiffuseAlbedo.Connect(0, AddBinary<UMaterialExpressionAppendVector>(Material, TexCoord, AddConstant(Material, 0.5f)));
		Slab->EmissiveColor.Connect(0, AddBinary<UMaterialExpressionMultiply>(Material, AddExpression<UMaterialExpressionVertexColor>(Material), AddConstant(Material, 0.5f)));
		Slab->Normal.Connect(0, AddTexCoordNormal(Material, TexCoord));
		Material.GetEditorOnlyData()->FrontMaterial.Connect(0, Slab);
	}

	static void BuildLightmassSubstrateSlabTranslucent(UMaterial& Material)
	{
		BuildLightmassSubstrateSlab(Material);
		Material.BlendMode = BLEND_Translucent;
	}

	// Inputs Lightmass substitutes, inside a Substrate front material. Legacy does not substitute them there, so its
	// reference uses the substituted values directly.
	static void BuildLightmassSubstrateSlabSubstitutedInputsGraph(UMaterial& Material, bool bLegacyReference)
	{
		UMaterialExpression* TexCoord = AddExpression<UMaterialExpressionTextureCoordinate>(Material);
		UMaterialExpressionSubstrateSlabBSDF* Slab = AddExpression<UMaterialExpressionSubstrateSlabBSDF>(Material);

		UMaterialExpression* LightmassValue = AddBinary<UMaterialExpressionAppendVector>(Material, TexCoord, AddConstant(Material, 0.5f));
		if (bLegacyReference)
		{
			Slab->DiffuseAlbedo.Connect(0, LightmassValue);
		}
		else
		{
			UMaterialExpressionLightmassReplace* LightmassReplace = AddExpression<UMaterialExpressionLightmassReplace>(Material);
			LightmassReplace->Realtime.Connect(0, AddConstant3(Material, FLinearColor(1.0f, 0.0f, 0.0f)));
			LightmassReplace->Lightmass.Connect(0, LightmassValue);
			Slab->DiffuseAlbedo.Connect(0, LightmassReplace);
		}

		UMaterialExpression* StaticIndirect = AddConstant3(Material, FLinearColor(0.1f, 0.2f, 0.3f));
		if (bLegacyReference)
		{
			Slab->EmissiveColor.Connect(0, StaticIndirect);
		}
		else
		{
			UMaterialExpressionGIReplace* GIReplace = AddExpression<UMaterialExpressionGIReplace>(Material);
			GIReplace->Default.Connect(0, AddConstant3(Material, FLinearColor(1.0f, 0.0f, 0.0f)));
			GIReplace->StaticIndirect.Connect(0, StaticIndirect);
			Slab->EmissiveColor.Connect(0, GIReplace);
		}

		Material.GetEditorOnlyData()->FrontMaterial.Connect(0, Slab);
	}

	static void BuildLightmassSubstrateSlabSubstitutedInputs(UMaterial& Material)
	{
		BuildLightmassSubstrateSlabSubstitutedInputsGraph(Material, false);
	}

	static void BuildLightmassSubstrateSlabSubstitutedInputsReference(UMaterial& Material)
	{
		BuildLightmassSubstrateSlabSubstitutedInputsGraph(Material, true);
	}

	static const TMap<FString, FLightmassCase>& GetLightmassCases()
	{
		static const TMap<FString, FLightmassCase> LightmassCases =
		{
			{ TEXT("Opaque"),						{ .BuildMaterial = &BuildLightmassOpaque } },
			{ TEXT("SubstitutedInputs"),			{ .BuildMaterial = &BuildLightmassSubstitutedInputs } },
			{ TEXT("Translucent"),					{ .BuildMaterial = &BuildLightmassTranslucent } },
			{ TEXT("Masked"),						{ .BuildMaterial = &BuildLightmassMasked } },
			{ TEXT("Modulate"),						{ .BuildMaterial = &BuildLightmassModulate } },
			{ TEXT("TextureDynamicSwitch"),			{ .BuildMaterial = &BuildLightmassTextureDynamicSwitch, .BuildLegacyReference = &BuildLightmassTextureStaticSwitch } },
			{ TEXT("SubstrateSlab"),				{ .BuildMaterial = &BuildLightmassSubstrateSlab, .bRequiresSubstrate = true } },
			{ TEXT("SubstrateSlabTranslucent"),		{ .BuildMaterial = &BuildLightmassSubstrateSlabTranslucent, .bRequiresSubstrate = true } },
			{ TEXT("SubstrateSlabSubstitutedInputs"),
				{
					.BuildMaterial = &BuildLightmassSubstrateSlabSubstitutedInputs,
					.BuildLegacyReference = &BuildLightmassSubstrateSlabSubstitutedInputsReference,
					.bRequiresSubstrate = true,
				}
			},
		};
		return LightmassCases;
	}

	// Shared test flow.

	static bool CanRunCase(FAutomationTestBase& Test, bool bRequiresSubstrate)
	{
		if (bRequiresSubstrate && !Substrate::IsSubstrateEnabled())
		{
			Test.AddInfo(TEXT("Skipped: Substrate is disabled."));
			return false;
		}
		return true;
	}

	static TStrongObjectPtr<UMaterial> CreateMaterial(FBuildMaterialFunction BuildMaterial, FBuildMaterialFunction BuildLegacyReference, bool bUseNewTranslator)
	{
		TStrongObjectPtr<UMaterial> Material(NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient));
		Material->bMaterialTranslatorProfileOverridden = true;
		Material->MaterialTranslatorProfile = bUseNewTranslator ? EMaterialTranslatorProfile::Compatibility : EMaterialTranslatorProfile::Legacy;
		Material->SetShadingModel(MSM_DefaultLit);
		if (!bUseNewTranslator && BuildLegacyReference)
		{
			BuildLegacyReference(*Material);
		}
		else
		{
			BuildMaterial(*Material);
		}
		Material->PostEditChange();
		return Material;
	}

	// Checks the material compiled with the requested translator, so the comparison is meaningful.
	static bool TestMaterialCompiled(FAutomationTestBase& Test, const UMaterialInterface& Material, bool bUseNewTranslator)
	{
		const TCHAR* TranslatorName = bUseNewTranslator ? TEXT("MIR") : TEXT("legacy");
		const FMaterialResource* Resource = Material.GetMaterialResource(GMaxRHIShaderPlatform);
		if (!Resource)
		{
			Test.AddError(FString::Printf(TEXT("The %s material has no resource."), TranslatorName));
			return false;
		}

		for (const FString& CompileError : Resource->GetCompileErrors())
		{
			Test.AddError(FString::Printf(TEXT("The %s material failed to compile: %s"), TranslatorName, *CompileError));
		}

		const FMaterialShaderMap* ShaderMap = Resource->GetGameThreadShaderMap();
		if (!ShaderMap || ShaderMap->GetShaderMapId().bUsingNewHLSLGenerator != bUseNewTranslator)
		{
			Test.AddError(FString::Printf(TEXT("The %s material was not compiled with the %s translator."), TranslatorName, TranslatorName));
			return false;
		}
		return Resource->GetCompileErrors().IsEmpty();
	}

	static int32 GetChannelDifference(const FColor& A, const FColor& B)
	{
		return FMath::Max(FMath::Max(FMath::Abs(A.R - B.R), FMath::Abs(A.G - B.G)), FMath::Max(FMath::Abs(A.B - B.B), FMath::Abs(A.A - B.A)));
	}

	static float GetChannelDifference(const FFloat16Color& A, const FFloat16Color& B)
	{
		const FLinearColor LinearA = A.GetFloats();
		const FLinearColor LinearB = B.GetFloats();
		return FMath::Max(FMath::Max(FMath::Abs(LinearA.R - LinearB.R), FMath::Abs(LinearA.G - LinearB.G)), FMath::Max(FMath::Abs(LinearA.B - LinearB.B), FMath::Abs(LinearA.A - LinearB.A)));
	}

	static FString SampleToString(const FColor& Sample)
	{
		return Sample.ToString();
	}

	static FString SampleToString(const FFloat16Color& Sample)
	{
		return Sample.GetFloats().ToString();
	}

	template<typename SampleType, typename DifferenceType>
	static void TestSamplesMatch(FAutomationTestBase& Test, const FString& What, TConstArrayView<SampleType> LegacySamples, TConstArrayView<SampleType> NewSamples, DifferenceType Tolerance)
	{
		if (LegacySamples.Num() != NewSamples.Num())
		{
			Test.AddError(FString::Printf(TEXT("%s: legacy exported %d samples, MIR %d."), *What, LegacySamples.Num(), NewSamples.Num()));
			return;
		}

		int32 NumMismatches = 0;
		DifferenceType MaxDifference = 0;
		int32 FirstMismatch = INDEX_NONE;
		for (int32 Index = 0; Index < LegacySamples.Num(); ++Index)
		{
			const DifferenceType Difference = GetChannelDifference(LegacySamples[Index], NewSamples[Index]);
			MaxDifference = FMath::Max(MaxDifference, Difference);
			if (Difference > Tolerance)
			{
				FirstMismatch = FirstMismatch == INDEX_NONE ? Index : FirstMismatch;
				++NumMismatches;
			}
		}

		if (NumMismatches > 0)
		{
			Test.AddError(FString::Printf(TEXT("%s: %d of %d samples differ by more than %s, by up to %s. First at sample %d: legacy %s, MIR %s."),
				*What, NumMismatches, LegacySamples.Num(), *LexToString(Tolerance), *LexToString(MaxDifference), FirstMismatch,
				*SampleToString(LegacySamples[FirstMismatch]), *SampleToString(NewSamples[FirstMismatch])));
		}
	}

	// Material bake flow.

	// Creates the material to bake, or a material instance of it when the case asks for one.
	static TStrongObjectPtr<UMaterialInterface> CreateBakeMaterial(const FBakeCase& BakeCase, bool bUseNewTranslator)
	{
		TStrongObjectPtr<UMaterial> Material = CreateMaterial(BakeCase.BuildMaterial, BakeCase.BuildLegacyReference, bUseNewTranslator);
		if (!BakeCase.bBakeMaterialInstance)
		{
			return TStrongObjectPtr<UMaterialInterface>(Material.Get());
		}

		// The instance keeps its parent alive.
		UMaterialInstanceConstant* Instance = NewObject<UMaterialInstanceConstant>(GetTransientPackage(), NAME_None, RF_Transient);
		Instance->GetPartial<FMaterialInstanceConstantBuildData>().SetParentEditorOnly(Material.Get());
		Instance->GetPartial<FMaterialInstanceConstantBuildData>().SetScalarParameterValueEditorOnly(FMaterialParameterInfo(TestScalarParameterName), 0.7f);
		Instance->PostEditChange();
		return TStrongObjectPtr<UMaterialInterface>(Instance);
	}

	static FBakeOutput Bake(UMaterialInterface& Material, const FBakeCase& BakeCase)
	{
		FMaterialData MaterialData;
		MaterialData.Material = &Material;
		MaterialData.bPerformBorderSmear = false;
		MaterialData.bPerformShrinking = false;
		MaterialData.bTangentSpaceNormal = BakeCase.bTangentSpaceNormal;
		MaterialData.BlendMode = BakeCase.BakeBlendMode;
		for (EMaterialProperty Property : BakeCase.Properties)
		{
			MaterialData.PropertySizes.Add(Property, FIntPoint(BakeSize, BakeSize));
		}

		// Without a mesh description, the bake renders a quad covering the whole UV space.
		FMeshData MeshData;

		TArray<FBakeOutput> Outputs;
		IMaterialBakingModule& Module = FModuleManager::LoadModuleChecked<IMaterialBakingModule>("MaterialBaking");
		Module.BakeMaterials({ &MaterialData }, { &MeshData }, Outputs);
		return Outputs.IsEmpty() ? FBakeOutput() : MoveTemp(Outputs[0]);
	}

	// Lightmass flow.

	struct FLightmassSamples
	{
		Lightmass::FMaterialData MaterialData;
		TArray<FFloat16Color> Diffuse;
		TArray<FFloat16Color> Emissive;
		TArray<FFloat16Color> Transmission;
		TArray<FFloat16Color> Normal;
	};

	static FLightmassSamples ExportForLightmass(FAutomationTestBase& Test, UMaterial& Material)
	{
		FLightmassSamples Samples;
		FLightmassMaterialRenderer Renderer;
		TMap<UMaterialInterface*, FMaterialExportDataEntry> ExportData;
		Renderer.BeginGenerateMaterialData(&Material, /*bInWantNormals*/ true, TEXT("MaterialExportTranslatorTests"), ExportData);
		GShaderCompilingManager->FinishAllCompilation();

		// The unwrap mesh is only read for landscape materials.
		const FLightmassMaterialExportSettings ExportSettings = { .UnwrapMesh = nullptr };
		if (!Renderer.GenerateMaterialData(nullptr, Material, ExportSettings, Samples.MaterialData, ExportData.FindChecked(&Material),
			Samples.Diffuse, Samples.Emissive, Samples.Transmission, Samples.Normal))
		{
			Test.AddError(TEXT("Failed to export the material for Lightmass."));
		}
		return Samples;
	}

	static void TestLightmassSamplesMatch(FAutomationTestBase& Test, const TCHAR* SampleName, int32 LegacySize, int32 NewSize, TConstArrayView<FFloat16Color> LegacySamples, TConstArrayView<FFloat16Color> NewSamples)
	{
		if (LegacySize != NewSize)
		{
			Test.AddError(FString::Printf(TEXT("%s: legacy exported size %d, MIR size %d."), SampleName, LegacySize, NewSize));
			return;
		}
		TestSamplesMatch(Test, SampleName, LegacySamples, NewSamples, LightmassChannelTolerance);
	}
}

IMPLEMENT_COMPLEX_AUTOMATION_TEST(
	FMaterialBakeTranslatorTest,
	"System.Engine.Materials.MIR.Export.MaterialBake",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::NonNullRHI | EAutomationTestFlags::EngineFilter)

void FMaterialBakeTranslatorTest::GetTests(TArray<FString>& OutBeautifiedNames, TArray<FString>& OutTestCommands) const
{
	for (const TPair<FString, MaterialExportTranslatorTests::FBakeCase>& BakeCase : MaterialExportTranslatorTests::GetBakeCases())
	{
		OutBeautifiedNames.Add(BakeCase.Key);
		OutTestCommands.Add(BakeCase.Key);
	}
}

bool FMaterialBakeTranslatorTest::RunTest(const FString& Parameters)
{
	using namespace MaterialExportTranslatorTests;

	const FBakeCase* BakeCase = GetBakeCases().Find(Parameters);
	if (!TestNotNull(TEXT("Bake case"), BakeCase))
	{
		return false;
	}

	if (!CanRunCase(*this, BakeCase->bRequiresSubstrate))
	{
		return true;
	}

	TStrongObjectPtr<UMaterialInterface> LegacyMaterial = CreateBakeMaterial(*BakeCase, false);
	TStrongObjectPtr<UMaterialInterface> NewMaterial = CreateBakeMaterial(*BakeCase, true);
	FAssetCompilingManager::Get().FinishAllCompilation();

	const bool bLegacyCompiled = TestMaterialCompiled(*this, *LegacyMaterial, false);
	const bool bNewCompiled = TestMaterialCompiled(*this, *NewMaterial, true);
	if (!bLegacyCompiled || !bNewCompiled)
	{
		return false;
	}

	const FBakeOutput LegacyOutput = Bake(*LegacyMaterial, *BakeCase);
	const FBakeOutput NewOutput = Bake(*NewMaterial, *BakeCase);

	for (EMaterialProperty Property : BakeCase->Properties)
	{
		const FString PropertyName = StaticEnum<EMaterialProperty>()->GetNameStringByValue(Property);
		const TArray<FColor>* LegacyPixels = LegacyOutput.PropertyData.Find(Property);
		const TArray<FColor>* NewPixels = NewOutput.PropertyData.Find(Property);
		if (!LegacyPixels || !NewPixels)
		{
			AddError(FString::Printf(TEXT("%s: missing from the %s bake."), *PropertyName, LegacyPixels ? TEXT("MIR") : TEXT("legacy")));
			continue;
		}
		TestSamplesMatch(*this, PropertyName, TConstArrayView<FColor>(*LegacyPixels), TConstArrayView<FColor>(*NewPixels), BakeChannelTolerance);
	}

	TestEqual(TEXT("Emissive scale"), NewOutput.EmissiveScale, LegacyOutput.EmissiveScale, UE_KINDA_SMALL_NUMBER);
	return true;
}

IMPLEMENT_COMPLEX_AUTOMATION_TEST(
	FLightmassExportTranslatorTest,
	"System.Engine.Materials.MIR.Export.Lightmass",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::NonNullRHI | EAutomationTestFlags::EngineFilter)

void FLightmassExportTranslatorTest::GetTests(TArray<FString>& OutBeautifiedNames, TArray<FString>& OutTestCommands) const
{
	for (const TPair<FString, MaterialExportTranslatorTests::FLightmassCase>& LightmassCase : MaterialExportTranslatorTests::GetLightmassCases())
	{
		OutBeautifiedNames.Add(LightmassCase.Key);
		OutTestCommands.Add(LightmassCase.Key);
	}
}

bool FLightmassExportTranslatorTest::RunTest(const FString& Parameters)
{
	using namespace MaterialExportTranslatorTests;

	const FLightmassCase* LightmassCase = GetLightmassCases().Find(Parameters);
	if (!TestNotNull(TEXT("Lightmass case"), LightmassCase))
	{
		return false;
	}

	if (!CanRunCase(*this, LightmassCase->bRequiresSubstrate))
	{
		return true;
	}

	TStrongObjectPtr<UMaterial> LegacyMaterial = CreateMaterial(LightmassCase->BuildMaterial, LightmassCase->BuildLegacyReference, false);
	TStrongObjectPtr<UMaterial> NewMaterial = CreateMaterial(LightmassCase->BuildMaterial, LightmassCase->BuildLegacyReference, true);
	FAssetCompilingManager::Get().FinishAllCompilation();

	const bool bLegacyCompiled = TestMaterialCompiled(*this, *LegacyMaterial, false);
	const bool bNewCompiled = TestMaterialCompiled(*this, *NewMaterial, true);
	if (!bLegacyCompiled || !bNewCompiled)
	{
		return false;
	}

	const FLightmassSamples Legacy = ExportForLightmass(*this, *LegacyMaterial);
	const FLightmassSamples New = ExportForLightmass(*this, *NewMaterial);

	TestLightmassSamplesMatch(*this, TEXT("Diffuse"), Legacy.MaterialData.DiffuseSize, New.MaterialData.DiffuseSize, Legacy.Diffuse, New.Diffuse);
	TestLightmassSamplesMatch(*this, TEXT("Emissive"), Legacy.MaterialData.EmissiveSize, New.MaterialData.EmissiveSize, Legacy.Emissive, New.Emissive);
	TestLightmassSamplesMatch(*this, TEXT("Transmission"), Legacy.MaterialData.TransmissionSize, New.MaterialData.TransmissionSize, Legacy.Transmission, New.Transmission);
	TestLightmassSamplesMatch(*this, TEXT("Normal"), Legacy.MaterialData.NormalSize, New.MaterialData.NormalSize, Legacy.Normal, New.Normal);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
