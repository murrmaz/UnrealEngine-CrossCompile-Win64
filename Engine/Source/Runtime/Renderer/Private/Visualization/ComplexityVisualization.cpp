// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ComplexityVisualization.h"
#include "DebugViewModeVisualizationInternal.h"
#include "Engine/Engine.h"
#include "RenderGraphUtils.h"
#include "SceneRendering.h"
#include "ScreenDebugCanvas.h"
#include "SystemTextures.h"
#include "DataDrivenShaderPlatformInfo.h"

class FVisualizeComplexityApplyPS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FVisualizeComplexityApplyPS);
	SHADER_USE_PARAMETER_STRUCT(FVisualizeComplexityApplyPS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT(FScreenPassTextureViewportParameters, Input)
		SHADER_PARAMETER_STRUCT(FScreenPassTextureViewportParameters, Output)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, InputTexture)
		SHADER_PARAMETER_SAMPLER(SamplerState, InputSampler)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D<uint>, QuadOverdrawTexture)
		SHADER_PARAMETER_TEXTURE(Texture2D, MiniFontTexture)
		SHADER_PARAMETER_ARRAY(FLinearColor, ShaderComplexityColors, [MaxNumShaderComplexityColors])
		SHADER_PARAMETER(FIntPoint, UsedQuadTextureSize)
		SHADER_PARAMETER(uint32, bLegend)
			SHADER_PARAMETER(uint32, DebugViewShaderMode)
		SHADER_PARAMETER(uint32, ColorSamplingMethod)
		SHADER_PARAMETER(float, ShaderComplexityColorCount)
		SHADER_PARAMETER(float, ComplexityScale)
		RENDER_TARGET_BINDING_SLOTS()
	END_SHADER_PARAMETER_STRUCT()

	enum class EQuadOverdraw
	{
		Disable,
		Enable,
		MAX
	};

	class FQuadOverdraw : SHADER_PERMUTATION_ENUM_CLASS("READ_QUAD_OVERDRAW", EQuadOverdraw);
	using FPermutationDomain = TShaderPermutationDomain<FQuadOverdraw>;

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		const FPermutationDomain PermutationVector(Parameters.PermutationId);
		if (PermutationVector.Get<FVisualizeComplexityApplyPS::FQuadOverdraw>() == FVisualizeComplexityApplyPS::EQuadOverdraw::Enable)
		{
			return SupportDebugViewShaderMode(DVSM_QuadComplexity, Parameters.Platform);
		}
		return true;
	}

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("MAX_NUM_COMPLEXITY_COLORS"), MaxNumShaderComplexityColors);
		// EVisualizeComplexityColorSamplingMethod values
		OutEnvironment.SetDefine(TEXT("CS_RAMP"), (uint32)FColorizeComplexityInputs::EColorSamplingMethod::Ramp);
		OutEnvironment.SetDefine(TEXT("CS_LINEAR"), (uint32)FColorizeComplexityInputs::EColorSamplingMethod::Linear);
		OutEnvironment.SetDefine(TEXT("CS_STAIR"), (uint32)FColorizeComplexityInputs::EColorSamplingMethod::Stair);
		// EDebugViewShaderMode values
		OutEnvironment.SetDefine(TEXT("DVSM_None"), (uint32)DVSM_None);
		OutEnvironment.SetDefine(TEXT("DVSM_ShaderComplexity"), (uint32)DVSM_ShaderComplexity);
		OutEnvironment.SetDefine(TEXT("DVSM_ShaderComplexityContainedQuadOverhead"), (uint32)DVSM_ShaderComplexityContainedQuadOverhead);
		OutEnvironment.SetDefine(TEXT("DVSM_ShaderComplexityBleedingQuadOverhead"), (uint32)DVSM_ShaderComplexityBleedingQuadOverhead);
		OutEnvironment.SetDefine(TEXT("DVSM_QuadComplexity"), (uint32)DVSM_QuadComplexity);
		OutEnvironment.SetDefine(TEXT("DVSM_LWCComplexity"), (uint32)DVSM_LWCComplexity);
	}
};

IMPLEMENT_GLOBAL_SHADER(FVisualizeComplexityApplyPS, "/Engine/Private/ShaderComplexityApplyPixelShader.usf", "Main", SF_Pixel);

float GetMaxShaderComplexityCount(ERHIFeatureLevel::Type FeatureLevel)
{
	switch (FeatureLevel)
	{
	case ERHIFeatureLevel::ES3_1:
		return GEngine->MaxES3PixelShaderAdditiveComplexityCount;
	default:
		return GEngine->MaxPixelShaderAdditiveComplexityCount;
	}
}

FScreenPassTexture AddColorizeComplexityPass(FRDGBuilder& GraphBuilder, const FViewInfo& View, const FColorizeComplexityInputs& Inputs)
{
	check(Inputs.SceneColor.IsValid());

	FScreenPassRenderTarget Output = Inputs.OverrideOutput;

	if (!Output.IsValid())
	{
		Output = FScreenPassRenderTarget::CreateFromInput(GraphBuilder, Inputs.SceneColor, View.GetOverwriteLoadAction(), TEXT("VisualizeComplexity"));
	}

	const FScreenPassTextureViewport InputViewport(Inputs.SceneColor);
	const FScreenPassTextureViewport OutputViewport(Output);

	FVisualizeComplexityApplyPS::FParameters* PassParameters = GraphBuilder.AllocParameters<FVisualizeComplexityApplyPS::FParameters>();
	PassParameters->RenderTargets[0] = Output.GetRenderTargetBinding();
	PassParameters->Input = GetScreenPassTextureViewportParameters(InputViewport);
	PassParameters->Output = GetScreenPassTextureViewportParameters(OutputViewport);
	PassParameters->InputTexture = Inputs.SceneColor.Texture;
	PassParameters->InputSampler = TStaticSamplerState<SF_Bilinear, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI();

	{
		const int32 ClampedColorCount = FMath::Min<int32>(Inputs.Colors.Num(), MaxNumShaderComplexityColors);
		if (ClampedColorCount > 0)
		{
			for (int32 ColorIndex = 0; ColorIndex < ClampedColorCount; ColorIndex++)
			{
				PassParameters->ShaderComplexityColors[ColorIndex] = Inputs.Colors[ColorIndex];
			}
			PassParameters->ShaderComplexityColorCount = ClampedColorCount;
		}
		else // Otherwise fallback to a safe value.
		{
			PassParameters->ShaderComplexityColors[0] = FLinearColor::Gray;
			PassParameters->ShaderComplexityColorCount = 1;
		}
	}

	const uint32 ShaderComplexityColorCount = PassParameters->ShaderComplexityColorCount;

	PassParameters->MiniFontTexture = GetMiniFontTexture();

	const EDebugViewShaderMode DebugViewShaderMode = Inputs.DebugViewShaderMode;

	const bool bUsesQuadOverdraw = DebugViewShaderMode == DVSM_QuadComplexity || DebugViewShaderMode == DVSM_ShaderComplexityContainedQuadOverhead;
	PassParameters->DebugViewShaderMode = DebugViewShaderMode;
	FVisualizeComplexityApplyPS::EQuadOverdraw QuadOverdrawEnum = FVisualizeComplexityApplyPS::EQuadOverdraw::Disable;

	if (bUsesQuadOverdraw && Inputs.QuadOverdrawTexture)
	{
		PassParameters->QuadOverdrawTexture = HasBeenProduced(Inputs.QuadOverdrawTexture) ? Inputs.QuadOverdrawTexture : GSystemTextures.GetZeroUIntDummy(GraphBuilder);
		QuadOverdrawEnum = FVisualizeComplexityApplyPS::EQuadOverdraw::Enable;
	}

	PassParameters->bLegend = Inputs.bDrawLegend;
	PassParameters->ColorSamplingMethod = (uint32)Inputs.ColorSamplingMethod;
	PassParameters->ComplexityScale = Inputs.ComplexityScale;
	PassParameters->UsedQuadTextureSize = FIntPoint(View.ViewRect.Size() + FIntPoint(1, 1)) / 2;

	FVisualizeComplexityApplyPS::FPermutationDomain PermutationVector;
	PermutationVector.Set<FVisualizeComplexityApplyPS::FQuadOverdraw>(QuadOverdrawEnum);
	TShaderMapRef<FVisualizeComplexityApplyPS> PixelShader(View.ShaderMap, PermutationVector);

	RDG_EVENT_SCOPE(GraphBuilder, "VisualizeComplexity");

	AddDrawScreenPass(GraphBuilder, RDG_EVENT_NAME("Visualizer"), View, FScreenPassTextureViewport(Output), InputViewport, PixelShader, PassParameters);

	Output.LoadAction = ERenderTargetLoadAction::ELoad;

	AddDrawScreenDebugPass(GraphBuilder, RDG_EVENT_NAME("Overlay"), View, Output,
		[Output, &View, ShaderComplexityColorCount, DebugViewShaderMode](FScreenDebugCanvas& Canvas)
	{
		const float DPIScale = Canvas.GetDPIScale();
		Canvas.SetBaseTransform(FMatrix(FScaleMatrix(DPIScale)* FScreenDebugCanvas::CalcBaseTransform2D(Canvas.GetViewRect().Width(), Canvas.GetViewRect().Height())));

		auto DrawString = [&](int X, int Y, const TCHAR* Text, const FLinearColor& Color = FLinearColor(0.5f, 0.5f, 0.5f)){
			Canvas.DrawShadowedString(X / DPIScale, Y / DPIScale, Text, Color);
		};

		const FIntPoint CanvasMin(0, 0);
		const FIntPoint CanvasMax = Output.ViewRect.Max - Output.ViewRect.Min;

		if (DebugViewShaderMode == DVSM_QuadComplexity)
		{
			const int32 StartX = CanvasMin.X + 62;
			const int32 EndX = CanvasMax.X - 66;
			const int32 NumOffset = ShaderComplexityColorCount > 1 ? (EndX - StartX) / int32(ShaderComplexityColorCount - 1) : 0;

			// Too narrow for the labels.
			if (NumOffset > 0)
			{
				for (int32 PosX = StartX, Number = 0; PosX <= EndX; PosX += NumOffset, ++Number)
				{
					FString Line;
					Line = FString::Printf(TEXT("%d"), Number);
					DrawString(PosX, CanvasMax.Y - 87, *Line);
				}
			}
		}
		else
		{
			DrawString(CanvasMin.X + 63, CanvasMax.Y - 51, TEXT("Good"));
			DrawString(CanvasMin.X + 63 + (int32)(Output.ViewRect.Width() * 107.0f / 397.0f), CanvasMax.Y - 51, TEXT("Bad"));
			DrawString(CanvasMax.X - 170, CanvasMax.Y - 51, TEXT("Extremely bad"));

			DrawString(CanvasMin.X + 62, CanvasMax.Y - 87, TEXT("0"));

			if (DebugViewShaderMode == DVSM_LWCComplexity)
			{
#if WITH_DEBUG_VIEW_MODES
				extern float GMaxLWCComplexity;
				FString Line = FString::Printf(TEXT("r.ShaderComplexity.MaxLWCComplexity=%d"), (int32)GMaxLWCComplexity);
				DrawString(CanvasMax.X - 430, CanvasMax.Y - 88, *Line);
#endif
			}
			else
			{
				FString Line = FString::Printf(TEXT("MaxShaderComplexityCount=%d"), (int32)GetMaxShaderComplexityCount(View.GetFeatureLevel()));
				DrawString(CanvasMax.X - 330, CanvasMax.Y - 88, *Line);
			}
		}
	});

	return MoveTemp(Output);
}
void SetupDebugViewModeComplexityInputs(FColorizeComplexityInputs& Inputs, EDebugViewShaderMode DebugViewShaderMode, FRDGTextureRef QuadOverdrawTexture)
{
	Inputs.DebugViewShaderMode = DebugViewShaderMode;
	Inputs.QuadOverdrawTexture = QuadOverdrawTexture;
	Inputs.bDrawLegend = true;

	if (DebugViewShaderMode == DVSM_QuadComplexity)
	{
		// The quad overdraw is drawn in steps of NormalizedQuadComplexityValue, one per color.
		Inputs.Colors = GEngine->QuadComplexityColors;
		Inputs.ColorSamplingMethod = FColorizeComplexityInputs::EColorSamplingMethod::Stair;
		Inputs.ComplexityScale = 1.0f / (float)(GEngine->QuadComplexityColors.Num() - 1) / NormalizedQuadComplexityValue;
	}
	else
	{
		Inputs.Colors = GEngine->ShaderComplexityColors;
		Inputs.ColorSamplingMethod = FColorizeComplexityInputs::EColorSamplingMethod::Ramp;
		Inputs.ComplexityScale = 1.0f;
	}
}

#if UE_WITH_RENDER_VISUALIZATION && WITH_DEBUG_VIEW_MODES

namespace UE::Renderer::DebugViewModes::Complexity
{
	using Private::FEndpointMode;

	TConstArrayView<FEndpointMode> GetEndpointModes()
	{
		static const FEndpointMode EndpointModes[] =
		{
			{
				.Mode = DVSM_ShaderComplexity,
				.Endpoint = ShaderComplexityEndpoint,
				.Output = ComplexityEndpointOutput,
				.NaniteMode = Nanite::EDebugViewMode::ShaderComplexity,
				.Description = INVTEXT(
					"The shader cost of the draws covering each pixel, summed over the draws, including occluded and translucent ones.\n"
					"Complexity: RGBA16F at render resolution:\n"
					" R: pixel shader instructions / budget\n"
					" G: vertex shader instructions / budget\n"
					" B: draw count / 32\n"
					" A: unused\n"
					"Budget: MaxPixelShaderAdditiveComplexityCount (ES3.1: MaxES3PixelShaderAdditiveComplexityCount) of the engine ini.\n"
					"Nanite geometry is costed per material and pixel, against the budget + r.Nanite.Visualize.ComplexityOverhead, and counts as a single draw.\n"
					"Not with ray traced overlays or mobile multi-view, not in shipping builds."),
			},
			{
				.Mode = DVSM_ShaderComplexityContainedQuadOverhead,
				.Endpoint = ShaderComplexityContainedQuadOverheadEndpoint,
				.Output = ComplexityEndpointOutput,
				.NaniteMode = Nanite::EDebugViewMode::ShaderComplexity,
				.Description = INVTEXT(
					"The shader cost of the draws covering each pixel, as MetaPass.ShaderComplexity, with the cost of the helper lanes of partially covered 2x2 quads.\n"
					"Complexity: RGBA16F at render resolution:\n"
					" R: pixel shader instructions / budget, per draw scaled by 4 / the number of pixels of the pixel's 2x2 quad the draw covers\n"
					" G: vertex shader instructions / budget\n"
					" B: draw count / 32\n"
					" A: unused\n"
					"Budget: MaxPixelShaderAdditiveComplexityCount (ES3.1: MaxES3PixelShaderAdditiveComplexityCount) of the engine ini.\n"
					"Nanite geometry is costed as in MetaPass.ShaderComplexity, without quad overhead.\n"
					"No quad overhead on Metal. Not with ray traced overlays or mobile multi-view, not in shipping builds."),
			},
			{
				.Mode = DVSM_ShaderComplexityBleedingQuadOverhead,
				.Endpoint = ShaderComplexityBleedingQuadOverheadEndpoint,
				.Output = ComplexityEndpointOutput,
				.NaniteMode = Nanite::EDebugViewMode::ShaderComplexity,
				.Description = INVTEXT(
					"The shader cost of the draws covering each pixel, as MetaPass.ShaderComplexity, charging each covered pixel a full 2x2 quad.\n"
					"Complexity: RGBA16F at render resolution:\n"
					" R: 4 x pixel shader instructions / budget\n"
					" G: vertex shader instructions / budget\n"
					" B: draw count / 32\n"
					" A: unused\n"
					"Budget: MaxPixelShaderAdditiveComplexityCount (ES3.1: MaxES3PixelShaderAdditiveComplexityCount) of the engine ini.\n"
					"Nanite geometry is costed as in MetaPass.ShaderComplexity, without quad overhead.\n"
					"No quad overhead on Metal. Not with ray traced overlays or mobile multi-view, not in shipping builds."),
			},
			{
				.Mode = DVSM_QuadComplexity,
				.Endpoint = QuadComplexityEndpoint,
				.Output = ComplexityEndpointOutput,
				.NaniteMode = Nanite::EDebugViewMode::ShaderComplexity,
				.Description = INVTEXT(
					"The 2x2 quad overdraw of the draws covering each pixel, including occluded and translucent ones.\n"
					"Complexity: RGBA16F at render resolution:\n"
					" R: quad overdraw / 16: summed over the draws, 4 / the number of pixels of the pixel's 2x2 quad the draw covers\n"
					" G: draw count / 16\n"
					" B: draw count / 16\n"
					" A: unused\n"
					"Nanite geometry is drawn as in MetaPass.ShaderComplexity.\n"
					"Metal counts every draw as a full quad. Not with ray traced overlays or mobile multi-view, not in shipping builds."),
			},
			{
				.Mode = DVSM_LWCComplexity,
				.Endpoint = LWCComplexityEndpoint,
				.Output = ComplexityEndpointOutput,
				.NaniteMode = Nanite::EDebugViewMode::LWCComplexity,
				.Description = INVTEXT(
					"The large world coordinate function usage of the materials of the draws covering each pixel, summed over the draws, including occluded and translucent ones.\n"
					"Complexity: RGBA16F at render resolution:\n"
					" R: (pixel shader LWC cost + 1) / r.ShaderComplexity.MaxLWCComplexity\n"
					" G: (vertex shader LWC cost + 1) / r.ShaderComplexity.MaxLWCComplexity\n"
					" B: unused\n"
					" A: unused\n"
					"LWC cost: the material's estimated LWC function usage.\n"
					"Nanite geometry is costed per material and pixel, with its compute shader cost, if any, in both R and G, and without the + 1.\n"
					"Not with ray traced overlays or mobile multi-view, not in shipping builds."),
			},
		};
		return EndpointModes;
	}

	void AddPassOutputs(FRDGBuilder& GraphBuilder, FIntPoint Extent, EDebugViewShaderMode Mode, Private::FDebugViewPassOutputs& Outputs)
	{
		if (Mode != DVSM_QuadComplexity && Mode != DVSM_ShaderComplexityContainedQuadOverhead)
		{
			return;
		}

		// See QuadOverdraw.ush.
		const FIntPoint QuadExtent = FIntPoint::DivideAndRoundUp(Extent, 2);
		const FRDGTextureDesc QuadOverdrawDesc = FRDGTextureDesc::Create2D(FIntPoint(2 * QuadExtent.X, QuadExtent.Y), PF_R32_UINT,
			FClearValueBinding::None, TexCreate_ShaderResource | TexCreate_UAV);
		Outputs.QuadOverdraw = GraphBuilder.CreateTexture(QuadOverdrawDesc, TEXT("MetaPass.QuadOverdraw"));
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Outputs.QuadOverdraw), 0u);
	}

	void Compose(FRDGBuilder& GraphBuilder, const FSceneRenderer& Renderer, int32 ViewIndex, const FEndpointMode& EndpointMode,
		const FScreenPassTexture& DebugView, const FScreenPassTexture& AuthoringOverlay, const FScreenPassRenderTarget& Output, EDisplayColorEncoding OutputEncoding)
	{
		using namespace UE::Renderer::ViewModes;

		const FViewInfo& View = Renderer.Views[ViewIndex];

		// Colorized at the output resolution, so the legend is drawn at its size.
		const FIntPoint ColorizedSize = Output.ViewRect.Size();
		const FRDGTextureDesc ColorizedDesc = FRDGTextureDesc::Create2D(ColorizedSize, PF_B8G8R8A8, FClearValueBinding::None,
			TexCreate_ShaderResource | TexCreate_RenderTargetable);
		FRDGTextureRef Colorized = GraphBuilder.CreateTexture(ColorizedDesc, TEXT("MetaPass.ComplexityVisualization"));

		// It shows the part of the view that is presented, so the legend isn't cropped or scaled with the view.
		const FBox2f CropUVRect = GetViewCropUVRect(View);
		const FVector2f ComplexitySize(DebugView.ViewRect.Size());
		FScreenPassTexture CroppedComplexity = DebugView;
		CroppedComplexity.ViewRect = FIntRect(
			DebugView.ViewRect.Min + FIntPoint(FMath::RoundToInt(CropUVRect.Min.X * ComplexitySize.X), FMath::RoundToInt(CropUVRect.Min.Y * ComplexitySize.Y)),
			DebugView.ViewRect.Min + FIntPoint(FMath::RoundToInt(CropUVRect.Max.X * ComplexitySize.X), FMath::RoundToInt(CropUVRect.Max.Y * ComplexitySize.Y)));

		FColorizeComplexityInputs PassInputs;
		PassInputs.OverrideOutput = FScreenPassRenderTarget(Colorized, FIntRect(FIntPoint::ZeroValue, ColorizedSize), ERenderTargetLoadAction::ENoAction);
		PassInputs.SceneColor = CroppedComplexity;
		// The quad overhead is already in the complexity.
		SetupDebugViewModeComplexityInputs(PassInputs, EndpointMode.Mode, /*QuadOverdrawTexture=*/nullptr);
		AddColorizeComplexityPass(GraphBuilder, View, PassInputs);

		const FViewLayer Layers[] =
		{
			// The colors are display-referred, as they were drawn into the view family's target.
			{ .Texture = FScreenPassTexture(Colorized), .Flags = EDisplayCompositeFlags::SRGB, .bCroppedToOutput = true },
			{ .Texture = AuthoringOverlay },
		};
		AddViewLayersPass(GraphBuilder, View, FScreenPassTexture(), false, Layers, Output, OutputEncoding);
	}
}

#endif // UE_WITH_RENDER_VISUALIZATION && WITH_DEBUG_VIEW_MODES

