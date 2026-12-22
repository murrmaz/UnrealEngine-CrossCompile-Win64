// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/Translation/MaterialSceneTextureTranslation.h"

#if WITH_EDITOR

#include "MaterialShared.h"
#include "Materials/Material.h"
#include "Materials/MaterialExpressionDBufferTexture.h"
#include "Materials/MaterialExpressionPathTracingBufferTexture.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialModuleData.h"
#include "MaterialSceneTextureId.h"
#include "MIR/MIRExtern.h"
#include "RenderUtils.h"

namespace MaterialTranslation
{

// The type of the scene textures: spelled by their id in HLSL, e.g. PPI_CustomDepth.
struct FSceneTextureType final : MIR::TUserType<FSceneTextureType>
{
	virtual FString GetSpelling() const override
	{
		return TEXT("FSceneTexture");
	}

	virtual FStringView GetHLSLSpelling() const override
	{
		return TEXTVIEW("int");
	}
};

enum class EScreenTexture : uint8
{
	SceneTexture,
	UserSceneTexture,
	SceneColor,
	SceneDepth,
	SceneDepthWithoutWater,
	DBufferTexture,
	// Forces NEEDS_SCENE_TEXTURES + bNeedsSceneTextures on without marking any specific PPI id as used (we don't know which).
	SceneTextureForceNeeds,
};

// Reference to various types of full screen textures accessible by expressions.  These
// generally involve custom code to set data in the compilation output, extensive validation
// logic, and HLSL generation deferred to the analyzer for the case of UserSceneTextures.
struct FScreenTextureExtern
{
	EScreenTexture Kind;

	union
	{
		ESceneTextureId SceneTextureId{};
		EDBufferTextureId DBufferTextureId;
	};

	FName UserSceneTexture;

	// Only used to query the scene texture view size, which doesn't sample the texture. The legacy translator
	// neither marks the texture as used nor validates the lookup for it.
	bool bViewSizeOnly = false;

	FScreenTextureExtern(ESceneTextureId InId)
	: Kind{ EScreenTexture::SceneTexture }
	, SceneTextureId{ InId }
	{
	}

	FScreenTextureExtern(FName InUserSceneTexture)
	: Kind{ EScreenTexture::UserSceneTexture }
	, UserSceneTexture{ InUserSceneTexture }
	{
	}

	FScreenTextureExtern(EDBufferTextureId DBufferTextureId)
	: Kind{ EScreenTexture::DBufferTexture }
	, DBufferTextureId { DBufferTextureId }
	{
	}

	FScreenTextureExtern(EScreenTexture TextureKind)
	: Kind(TextureKind)
	{
	}

	bool EmitsHLSLExpression() const
	{
		switch (Kind)
		{
			case EScreenTexture::SceneTexture:
			case EScreenTexture::UserSceneTexture:
			case EScreenTexture::DBufferTexture:
				return true;
			default:
				return false;
		}
	}

	MIR::FExternInfo GetInfo() const
	{
		// Scene and user scene textures are objects the emitter's sampling functions read.
		const bool bIsSceneTexture = Kind == EScreenTexture::SceneTexture || Kind == EScreenTexture::UserSceneTexture;
		return {
			.Name = TEXTVIEW("ScreenTexture"),
			.Type = bIsSceneTexture ? GetSceneTextureType() : MIR::FType::MakeIntScalar(),
			// If no expression is emitted we force inline to avoid assigning an empty string to a local.
			// Otherwise we just set the inline hint and allow the lowering to control inlining.
			.Flags = (EmitsHLSLExpression() ? MIR::EExternFlags::Inline : MIR::EExternFlags::ForceInline) | MIR::EExternFlags::Pure,
			// Every kind resolves to a screen texture fetch except ForceNeeds, which only turns defines on.
			.EstimatedTextureSamples = (Kind == EScreenTexture::SceneTextureForceNeeds || bViewSizeOnly) ? 0 : 1,
		};
	}

	void Analyze(MIR::FExternAnalysisContext& Context)
	{
		FMaterialModuleData& ModuleData = FMaterialModuleData::Get(*Context.Module);
		if (bViewSizeOnly)
		{
			return;
		}

		const UMaterial* Material = ModuleData.MaterialInterface->GetMaterial();
		FMaterialCompilationOutput& CompilationOutput = ModuleData.CompilationOutput;
		const EMaterialDomain MaterialDomain = ModuleData.MaterialDomain;

		switch (Kind)
		{
			case EScreenTexture::SceneTexture:
			case EScreenTexture::UserSceneTexture:
			{
				// TODO: If referenced from custom HLSL, this can be false. Revisit when custom HLSL support is added to the new translator.
				const bool bTextureLookup = true;

				// Add defines and compilation outputs.
				ModuleData.IntegerEnvironmentDefines.Add(FName("NEEDS_SCENE_TEXTURES"), 1);

				if (Kind == EScreenTexture::UserSceneTexture)
				{
					if (UserSceneTexture.IsNone())
					{
						Context.Error(TEXT("UserSceneTexture missing name. Value must be set to something other than None."));
						return;
					}
					else
					{
						// Allocate value during Analyze and check for failure. FindUserSceneTexture is later called during HLSL generation.
						SceneTextureId = (ESceneTextureId)CompilationOutput.FindOrAddUserSceneTexture(UserSceneTexture);
						if ((int32)SceneTextureId == INDEX_NONE)
						{
							Context.Error(FString::Printf(TEXT("Too many unique UserSceneTexture inputs in the post process material. Max allowed is %d."), UE::Materials::MaxPostProcessMaterialInputs));
							return;
						}
					}
				}

				CompilationOutput.bNeedsSceneTextures = true;
				CompilationOutput.SetIsSceneTextureUsed(SceneTextureId);

				if (SceneTextureId == PPI_SceneDepth)
				{
					ModuleData.bUsesSceneDepth = true;
				}

				// Substrate TODO:
				// When SceneTexture lookup is used, simple and single paths are disabled to ensure correct decoding.
				// Reading SceneTexture with Substrate implies unpacking material buffer data.
				// To avoid compiling out unpacking paths, force simple and single versions to be disabled.
				// FSubstrateCompilationContext& SubstrateContext = SubstrateCompilationContext[CurrentSubstrateCompilationContext];
				// SubstrateContext.SubstrateMaterialComplexity.bIsSimple = false;
				// SubstrateContext.SubstrateMaterialComplexity.bIsSingle = false;

				const EShaderPlatform Platform = ModuleData.ShaderPlatform;

				const bool bHasSingleLayerWaterSM =
					ModuleData.MaterialInterface->GetShadingModels().HasShadingModel(MSM_SingleLayerWater);

				if (bHasSingleLayerWaterSM && SceneTextureId != PPI_CustomDepth && SceneTextureId != PPI_CustomStencil)
				{
					Context.Error(TEXT("Only CustomDepth and CustomStencil can be sampled with SceneTexture when using the Single Layer Water shading model."));
				}

				if (SceneTextureId == PPI_DecalMask)
				{
					Context.Error(TEXT("Decal mask bit was moved from the GBuffer to the stencil buffer and is no longer available."));
				}

				if (MaterialDomain == MD_PostProcess && Material && Material->BlendableLocation == BL_SceneColorBeforeFog)
				{
					if (SceneTextureId == PPI_PostProcessInput1)
					{
						return Context.Error(TEXT("PostProcessInput1 (AfterDOF translucency) is not available for post process materials at location 'Scene Color Before Fog': translucency and depth of field have not been rendered yet."));
					}
				}

				if (MaterialDomain == MD_DeferredDecal)
				{
					const bool bSceneTextureSupportsDecal = SceneTextureId == PPI_SceneDepth || SceneTextureId == PPI_WorldNormal || SceneTextureId == PPI_CustomDepth || SceneTextureId == PPI_CustomStencil;

					if (!bSceneTextureSupportsDecal)
					{
						Context.Error(TEXT("Decals can only access SceneDepth, CustomDepth, CustomStencil, and WorldNormal."));
					}

					if (SceneTextureId == PPI_WorldNormal)
					{
						if (IsMobilePlatform(Platform) && !IsMobileDeferredShadingEnabled(Platform))
						{
							Context.Error(TEXT("Deferred decals require deferred shading for world normal access."));
						}
					}

					if (SceneTextureId == PPI_WorldNormal && !IsUsingDBuffers(Platform))
					{
						const bool bHasNormalConnected = Substrate::IsSubstrateEnabled() ? Material->IsPropertyConnected(MP_Normal) : Material->HasNormalConnected();
						if (bHasNormalConnected)
						{
							Context.Error(TEXT("Decals that read WorldNormal cannot output to Normal at the same time. Enable DBuffer to support this."));
						}
					}
				}

				bool bNeedsSceneTexturePostProcessInputs = false;
				if (bTextureLookup)
				{
					bNeedsSceneTexturePostProcessInputs =
						(SceneTextureId >= PPI_PostProcessInput0 && SceneTextureId <= PPI_PostProcessInput6)
						|| (SceneTextureId >= PPI_UserSceneTexture0 && SceneTextureId <= PPI_UserSceneTexture6)
						|| SceneTextureId == PPI_Velocity
						|| SceneTextureId == PPI_SceneColor;
				}

				if (SceneTextureId == PPI_Velocity && MaterialDomain != MD_PostProcess)
				{
					Context.Error(TEXT("Velocity scene textures are only available in post process materials."));
				}

				if (MaterialDomain != MD_DeferredDecal && MaterialDomain != MD_PostProcess)
				{
					if (!bHasSingleLayerWaterSM && IsOpaqueOrMaskedBlendMode(ModuleData.BlendMode))
					{
						Context.Error(TEXT("SceneTexture expressions cannot be used in opaque materials except with Single Layer Water."));
					}
					else if (bNeedsSceneTexturePostProcessInputs)
					{
						Context.Error(TEXT("SceneTexture expressions cannot use post process inputs or SceneColor outside post process materials."));
					}
				}

				if (SceneTextureId == PPI_SceneDepth && bTextureLookup && MaterialDomain != MD_PostProcess && !IsTranslucentBlendMode(ModuleData.BlendMode))
				{
					Context.Error(TEXT("Only transparent or post process materials can read from SceneDepth."));
				}
				break;
			}

			case EScreenTexture::SceneColor:
			{
				CompilationOutput.SetIsSceneTextureUsed(PPI_SceneColor);

				if (MaterialDomain != MD_Surface)
				{
					Context.Error(TEXT("SceneColor lookups are only available when MaterialDomain is Surface."));
				}

				const EShaderPlatform Platform = ModuleData.ShaderPlatform;
				if (IsMobilePlatform(Platform) && !IsMobileDeferredShadingEnabled(Platform))
				{
					Context.Error(TEXT("SceneColor lookups are only available when deferred shading is used."));
				}
				break;
			}

			case EScreenTexture::SceneTextureForceNeeds:
			{
				// Inline helper call with an unresolved id: force the define so it compiles, but don't mark any id used.
				ModuleData.IntegerEnvironmentDefines.Add(FName("NEEDS_SCENE_TEXTURES"), 1);
				CompilationOutput.bNeedsSceneTextures = true;
				break;
			}

			case EScreenTexture::SceneDepth:
			{
				ModuleData.bUsesSceneDepth = true;
				CompilationOutput.SetIsSceneTextureUsed(PPI_SceneDepth);

				if (ModuleData.MaterialInterface->IsTranslucencyWritingVelocity())
				{
					Context.Error(TEXT("Translucent materials writing velocity cannot read from SceneDepth."));
				}

				if (MaterialDomain != MD_PostProcess && !IsTranslucentBlendMode(ModuleData.BlendMode))
				{
					Context.Error(TEXT("Only transparent or post process materials can read from SceneDepth."));
				}
				break;
			}

			case EScreenTexture::SceneDepthWithoutWater:
			{
				if (MaterialDomain != MD_PostProcess)
				{
					if (!ModuleData.MaterialInterface->GetShadingModels().HasShadingModel(MSM_SingleLayerWater))
					{
						Context.Error(TEXT("Reading scene depth below water requires Single Layer Water or PostProcess domain."));
					}

					if (MaterialDomain != MD_Surface)
					{
						Context.Error(TEXT("SceneDepthWithoutWater requires Surface or PostProcess material domain."));
					}

					if (IsTranslucentBlendMode(ModuleData.BlendMode))
					{
						Context.Error(TEXT("SceneDepthWithoutWater cannot be used with translucent blend mode."));
					}
				}
				break;
			}

			case EScreenTexture::DBufferTexture:
			{
				ModuleData.EnvironmentDefines.Add(FName("Material_Uses_Decal_Lookup"));

				CompilationOutput.SetIsDBufferTextureUsed(DBufferTextureId);
				CompilationOutput.SetIsDBufferTextureLookupUsed(true);

				if (MaterialDomain != MD_Surface || IsTranslucentBlendMode(ModuleData.BlendMode))
				{
					Context.Error(TEXT("DBuffer scene textures are only available on opaque or masked surfaces."));
				}
				break;
			}
		}
	}

	void AnalyzeInStage(MIR::FExternAnalysisContext& Context, MIR::EStage Stage)
	{
		switch (Kind)
		{
			case EScreenTexture::SceneColor:
				if (Stage == MIR::Stage_Vertex)
				{
					Context.Error(TEXT("SceneColor is only supported in pixel shader input."));
				}
				break;

			case EScreenTexture::SceneDepth:
				if (Stage == MIR::Stage_Vertex)
				{
					EShaderPlatform Platform = FMaterialModuleData::Get(*Context.Module).ShaderPlatform;
					if (IsMobilePlatform(Platform) && MobileAllowFramebufferFetch(Platform) && !MobileUsesFullDepthPrepass(Platform))
					{
						Context.Error(TEXT("Cannot read scene depth from the vertex shader with the current Mobile configuration (full depth prepass required)."));
					}
				}
				break;

			case EScreenTexture::SceneDepthWithoutWater:
				if (Stage == MIR::Stage_Vertex)
				{
					Context.Error(TEXT("Cannot read SceneDepthWithoutWater from the vertex shader."));
				}
				break;

			default:
				break;
		}
	}

	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const
	{
		check(Printer.Differential == MIR::EExternDifferential::None);

		switch (Kind)
		{
			case EScreenTexture::SceneTexture:
			case EScreenTexture::UserSceneTexture:
				Printer << SceneTextureIdToHLSLString(SceneTextureId);
				break;

			case EScreenTexture::DBufferTexture:
				Printer << (int32)DBufferTextureId;
				break;

			default:
				// Marker kind, nothing to emit.
				break;
		}
	}

	void CopyTo(FScreenTextureExtern& Other) const
	{
		Other.Kind = Kind;
		Other.SceneTextureId = SceneTextureId;
		Other.UserSceneTexture = UserSceneTexture;
		Other.bViewSizeOnly = bViewSizeOnly;
	}
};

struct FPathTracingBufferTextureExtern
{
	EPathTracingBufferTextureId PathTracingBufferTextureId;

	MIR::FExternInfo GetInfo() const
	{
		return {
			.Name = TEXT("PathTracingBufferTexture"),
			.Type  = MIR::FType::MakeFloatVector(4),
			.Flags = MIR::EExternFlags::Inline | MIR::EExternFlags::ZeroDifferentials | MIR::EExternFlags::Pure,
			.EstimatedTextureSamples = 1,
		};
	}

	void Analyze(MIR::FExternAnalysisContext& Context)
	{
		FMaterialModuleData::Get(*Context.Module).CompilationOutput.SetIsPathTracingBufferTextureUsed((int32)PathTracingBufferTextureId);
	}

	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const
	{
		Printer << TEXT("MaterialExpressionPathTracingBufferTextureLookup(Parameters, $0, $1)");
	}
};

// The definition of the scene texture SceneTexture, null if it isn't one.
static const FScreenTextureExtern* FindSceneTexture(MIR::FValueRef SceneTexture)
{
	return SceneTexture && SceneTexture->Type == GetSceneTextureType() ? SceneTexture->AsExternDefinition<FScreenTextureExtern>() : nullptr;
}

// Reads the screen texture Kind with Code at UV. The screen texture extern is an unprinted argument, so the analysis
// sees the read.
static MIR::FValueRef EmitScreenTextureSample(FMaterialEmitter& Em, EScreenTexture Kind, MIR::EExternSimpleType Type, const TCHAR* Code, MIR::FValueRef UV, bool bOffsetFraction, MIR::FValueRef Extra = {})
{
	const MIR::FValueRef TexCoords = MaterialTranslation::EmitSceneTextureUV(Em, Em.ConstantInt(0), UV, bOffsetFraction);
	const MIR::FValueRef ScreenTexture = Em.Extern<FScreenTextureExtern>({ Kind });
	return Extra
		? Em.Extern<MIR::FExternSimpleHLSL>({ Type, Code }, TexCoords, Extra, ScreenTexture)
		: Em.Extern<MIR::FExternSimpleHLSL>({ Type, Code }, TexCoords, ScreenTexture);
}

MIR::FType GetSceneTextureType()
{
	static const FSceneTextureType Type;
	return MIR::FType::MakeUserType(&Type);
}

MIR::FValueRef EmitSceneTexture(FMaterialEmitter& Em, ESceneTextureId Id)
{
	return Em.Extern<FScreenTextureExtern>({ Id });
}

MIR::FValueRef EmitUserSceneTexture(FMaterialEmitter& Em, FName Name)
{
	return Em.Extern<FScreenTextureExtern>({ Name });
}

MIR::FValueRef EmitSceneTextureSample(FMaterialEmitter& Em, MIR::FValueRef SceneTexture, MIR::FValueRef UV, bool bFiltered, bool bClamped)
{
	if (SceneTexture.IsPoison())
	{
		return SceneTexture;
	}
	if (UV.IsPoison())
	{
		return UV;
	}
	if (!SceneTexture)
	{
		return {};
	}
	if (!FindSceneTexture(SceneTexture))
	{
		return Em.Errorf(TEXT("Expected a scene texture, got a '%s'."), *SceneTexture->Type.GetSpelling());
	}

	// Not pure, so not inline either: with POST_PROCESS_PROPAGATE_ALPHA_INPUT, the first lookup of the input writes PropagatedAlpha.
	static const FMaterialEmitter::FExternInlineDeclaration SceneTextureLookupDecl{ .Type = MIR::FType::MakeFloatVector(4), .Flags = MIR::EExternFlags::ZeroDifferentials, .CodeHLSL = TEXT("SceneTextureLookup(Parameters, $0, $1, $2)") };
	return Em.Extern<FMaterialEmitter::FExternFromInlineDecl>(&SceneTextureLookupDecl, EmitSceneTextureUV(Em, SceneTexture, UV, false, bClamped), SceneTexture, Em.ConstantBool(bFiltered));
}

MIR::FValueRef EmitSceneTextureViewSize(FMaterialEmitter& Em, MIR::FValueRef SceneTexture)
{
	if (SceneTexture.IsNullOrPoison())
	{
		return SceneTexture;
	}
	const FScreenTextureExtern* Definition = FindSceneTexture(SceneTexture);
	if (!Definition)
	{
		return Em.Errorf(TEXT("Expected a scene texture, got a '%s'."), *SceneTexture->Type.GetSpelling());
	}

	// The view size doesn't read the texture, so it neither marks it used nor validates the lookup, like legacy. A user
	// scene texture is allocated by its use.
	MIR::FValueRef Texture = SceneTexture;
	if (Definition->Kind == EScreenTexture::SceneTexture)
	{
		FScreenTextureExtern ViewSizeExtern{ Definition->SceneTextureId };
		ViewSizeExtern.bViewSizeOnly = true;
		Texture = Em.Extern<FScreenTextureExtern>(ViewSizeExtern);
	}
	return Em.Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float4, TEXT("GetSceneTextureViewSize($0)") }, Texture);
}

MIR::FValueRef EmitSceneColorSample(FMaterialEmitter& Em, MIR::FValueRef UV, bool bOffsetFraction)
{
	return EmitScreenTextureSample(Em, EScreenTexture::SceneColor, MIR::EExternSimpleType::Float4, TEXT("DecodeSceneColorAndAlpharForMaterialNode($0)"), UV, bOffsetFraction);
}

MIR::FValueRef EmitSceneDepthSample(FMaterialEmitter& Em, MIR::FValueRef UV, bool bOffsetFraction)
{
	return EmitScreenTextureSample(Em, EScreenTexture::SceneDepth, MIR::EExternSimpleType::Float1, TEXT("CalcSceneDepth($0)"), UV, bOffsetFraction);
}

MIR::FValueRef EmitSceneDepthWithoutWaterSample(FMaterialEmitter& Em, MIR::FValueRef UV, bool bOffsetFraction, MIR::FValueRef FallbackDepth)
{
	return EmitScreenTextureSample(Em, EScreenTexture::SceneDepthWithoutWater, MIR::EExternSimpleType::Float1, TEXT("MaterialExpressionSceneDepthWithoutWater($0, $1)"), UV, bOffsetFraction, Em.CastToFloat(FallbackDepth, 1));
}

MIR::FValueRef EmitPixelSceneDepth(FMaterialEmitter& Em)
{
	// The screen texture extern is an unprinted argument, so the analysis sees the read.
	const MIR::FValueRef SceneDepth = Em.Nop(Em.Extern<FScreenTextureExtern>({ EScreenTexture::SceneDepth }));
	return Em.Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float1, TEXT("CalcSceneDepth(ScreenAlignedPosition(GetScreenPosition(Parameters)))") }, SceneDepth);
}

MIR::FValueRef EmitDBufferTextureSample(FMaterialEmitter& Em, EDBufferTextureId Id, MIR::FValueRef UV)
{
	const MIR::FValueRef TexCoords = EmitSceneTextureUV(Em, Em.ConstantInt(0), UV, false);
	return Em.Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float4, TEXT("MaterialExpressionDBufferTextureLookup(Parameters, $0, $1)") }, TexCoords, Em.Extern<FScreenTextureExtern>({ Id }));
}

MIR::FValueRef EmitPathTracingBufferTextureSample(FMaterialEmitter& Em, EPathTracingBufferTextureId Id, MIR::FValueRef UV)
{
	if (const MIR::FValueRef Error = Em.CheckMaterialDomainIsAnyOf({ MD_PostProcess }); Error.IsPoison())
	{
		return Error;
	}
	const MIR::FValueRef TexCoords = UV ? UV : Em.Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float2, TEXT("GetDefaultPathTracingBufferTextureUV(Parameters, 0)") });
	return Em.Extern<FPathTracingBufferTextureExtern>({ Id }, Em.CastToFloat(TexCoords, 2), Em.ConstantInt(Id));
}

MIR::FValueRef EmitSceneTextureUV(FMaterialEmitter& Em, MIR::FValueRef SceneTexture, MIR::FValueRef UV, bool bOffsetFraction, bool bClamped)
{
	if (bOffsetFraction)
	{
		const MIR::FValueRef Offset = UV ? Em.Cast(UV, MIR::FType::MakeFloatVector(2)) : Em.ConstantFloat2({ 0.0f, 0.0f });
		return Em.Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float2, TEXT("CalcScreenUVFromOffsetFraction(GetScreenPosition(Parameters), $0)") }, Offset);
	}
	if (UV)
	{
		// Convert from viewport to scene texture space
		return Em.Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float2, TEXT("ClampSceneTextureUV(ViewportUVToSceneTextureUV($0, $1), $1)") }, Em.Cast(UV, MIR::FType::MakeFloatVector(2)), SceneTexture);
	}
	const TCHAR* Code = bClamped ? TEXT("ClampSceneTextureUV(GetDefaultSceneTextureUV(Parameters, $0), $0)") : TEXT("GetDefaultSceneTextureUV(Parameters, $0)");
	return Em.Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float2, Code }, SceneTexture);
}

FString SceneTextureIdToHLSLString(ESceneTextureId TexId)
{
	// PPI_UserSceneTexture0-6 are emitted as symbols rather than numbers, so they can be remapped later using defines generated by GenerateUserSceneTextureRemapHLSLDefines.
	if (TexId >= PPI_UserSceneTexture0 && TexId <= PPI_UserSceneTexture6)
	{
		return FString::Printf(TEXT("PPI_UserSceneTexture%d"), TexId - PPI_UserSceneTexture0);
	}
	else
	{
		return FString::Printf(TEXT("%d"), TexId);
	}
}

MIR::FValueRef EmitCustomHLSLSceneTextureUse(FMaterialEmitter& Em, const FCustomHLSLSceneTextureRef& Ref)
{
	// An unresolved id only turns the scene texture defines on, without marking any id used.
	MIR::FValueRef Extern;
	if (Ref.bForceNeedsSceneTextures)
	{
		Extern = Em.Extern<FScreenTextureExtern>({ EScreenTexture::SceneTextureForceNeeds });
	}
	else if (Ref.bIsUserSceneTexture)
	{
		Extern = Em.Extern<FScreenTextureExtern>({ Ref.UserSceneTexture });
	}
	else
	{
		Extern = Em.Extern<FScreenTextureExtern>({ Ref.SceneTextureId });
	}
	return Em.Nop(MIR::FType::MakeIntScalar(), { &Extern, 1 });
}

} // namespace MaterialTranslation

#endif // WITH_EDITOR
