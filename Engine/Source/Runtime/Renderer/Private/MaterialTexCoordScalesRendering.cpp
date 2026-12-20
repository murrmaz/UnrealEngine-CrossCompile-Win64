// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "TileMeshRendering.h"

#if WITH_DEBUG_VIEW_MODES

#include "CanvasRenderContext.h"
#include "DebugViewModeHelpers.h"
#include "MeshPassProcessor.inl"
#include "RenderBroker.h"
#include "ScreenPass.h"
#include "TileMeshEndpoints.h"

void RespondToMaterialTexCoordScalesRequests(FRDGBuilder& GraphBuilder, UE::Renderer::Requests::FBroker& Broker, const FCanvasRenderContext& RenderContext,
	const FScene* Scene, const FViewInfo& View, EShadingPath ShadingPath, const FMeshBatch& Mesh, const FDrawTileMeshPassParameters& TilePassParameters)
{
	using namespace UE::Renderer::Requests;
	using namespace UE::Renderer::TileMesh::Endpoints;

	static const FText Description = INVTEXT(
		"Texture streaming data: the sampling scale (1 / UV derivative) of each texture the material samples, for a tile render\n"
		"drawing the material on a UV-space quad (see FMeshRenderer::RenderMaterialTexCoordScales). Deferred shading path only.\n"
		"Scales: PF_FloatRGBA, the size of the canvas viewport, 0 where the quad isn't drawn. 32x32 pixel tiles:\n"
		"- Tile column X holds the minimum scales of texture registers 4X to 4X+3 in R, G, B and A.\n"
		"- Tile row Y measures UV channel Y % 4; the material sees 0 for its other UV channels.\n"
		"- 256 means the register isn't sampled with that UV channel.");

	// The debug view mode mesh processor only supports the deferred shading path, and the platform may lack the mode's shaders.
	// Unanswered requests fail in Finish.
	const bool bSupported = ShadingPath == EShadingPath::Deferred
		&& AllowDebugViewShaderMode(DVSM_OutputMaterialTextureScales, View.GetShaderPlatform(), View.GetFeatureLevel());
	const TConstArrayView<const FRequest*> Requests = !bSupported ? TConstArrayView<const FRequest*>() : Broker.Offer(View, {
		.EndpointName = MaterialTexCoordScalesEndpoint,
		.PrimaryOutput = MaterialTexCoordScalesOutput,
		.Description = Description,
	});

	if (!Requests.IsEmpty())
	{
		RDG_EVENT_SCOPE(GraphBuilder, "MaterialTexCoordScales");

		// Drawn at the texture's origin: the shader derives tile indices from the absolute pixel position.
		const FIntRect CanvasViewportRect = RenderContext.GetViewportRect();
		const FIntRect ViewportRect(FIntPoint::ZeroValue, CanvasViewportRect.Size());
		FIntRect ScissorRect = RenderContext.GetScissorRect();
		if (ScissorRect.Area() > 0)
		{
			ScissorRect.Min -= CanvasViewportRect.Min;
			ScissorRect.Max -= CanvasViewportRect.Min;
		}

		FRDGTextureRef ScalesTexture = GraphBuilder.CreateTexture(
			FRDGTextureDesc::Create2D(ViewportRect.Size(), PF_FloatRGBA, FClearValueBinding::Transparent, TexCreate_RenderTargetable | TexCreate_ShaderResource),
			TEXT("MaterialTexCoordScales"));

		FDrawTileMeshPassParameters* PassParameters = GraphBuilder.AllocParameters<FDrawTileMeshPassParameters>();
		*PassParameters = TilePassParameters;
		PassParameters->RenderTargets[0] = FRenderTargetBinding(ScalesTexture, ERenderTargetLoadAction::EClear);
		PassParameters->DebugViewMode = CreateDebugViewModePassUniformBuffer(GraphBuilder, View, nullptr);

		AddDrawDynamicMeshPass(GraphBuilder, RDG_EVENT_NAME("OutputMaterialTextureScales"), PassParameters, View, ViewportRect, ScissorRect,
			[Scene, &View, &Mesh](FMeshPassDrawListContext* InDrawListContext)
		{
			FDebugViewModeMeshProcessor PassMeshProcessor(Scene, View.GetFeatureLevel(), &View, DVSM_OutputMaterialTextureScales, InDrawListContext);
			const uint64 DefaultBatchElementMask = ~0ull;
			PassMeshProcessor.AddMeshBatch(Mesh, DefaultBatchElementMask, nullptr);
		}, /*bForceStereoInstancingOff*/ false, /*bForceParallelSetupOff*/ true);

		for (const FRequest* Request : Requests)
		{
			FResponseBuilder Response;
			Response.Textures.Add({ .Name = MaterialTexCoordScalesOutput, .Texture = FScreenPassTexture(ScalesTexture, ViewportRect), .Flags = EResourceExportFlags::None });
			Broker.Respond(GraphBuilder, *Request, MoveTemp(Response));
		}
	}
}

#endif // WITH_DEBUG_VIEW_MODES
