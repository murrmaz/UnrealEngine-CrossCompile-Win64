// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "Containers/Array.h"
#include "Features/IModularFeature.h"
#include "Math/Vector2D.h"
#include "MeshDescription.h"

/**
 * The MeshAutoUV modular feature generates UVs for a mesh that has none. A plugin registers
 * the implementation. Automatic UVs are skipped when none is registered.
 */
class IGeometryProcessing_MeshAutoUV : public IModularFeature
{
public:
	virtual ~IGeometryProcessing_MeshAutoUV() = default;

	enum class EAutoUVMethod : uint8
	{
		PatchBuilder = 0,
		UVAtlas = 1,
		XAtlas = 2
	};

	struct FOptions
	{
		EAutoUVMethod Method = EAutoUVMethod::PatchBuilder;

		// UVAtlas parameters
		double UVAtlasStretch = 0.11f;
		int UVAtlasNumCharts = 0;

		// XAtlas parameters
		int XAtlasMaxIterations = 1;

		// PatchBuilder parameters
		int NumInitialPatches = 100;
		double CurvatureAlignment = 1.0;
		double MergingThreshold = 1.5;
		double MaxAngleDeviationDeg = 45.0;
		int SmoothingSteps = 5;
		double SmoothingAlpha = 0.25;

		bool bAutoPack = true;
		int PackingTargetWidth = 512;
	};

	enum class EResultCode
	{
		Success,
		UnknownError
	};

	struct FResults
	{
		EResultCode ResultCode = EResultCode::UnknownError;
	};

	virtual FOptions ConstructDefaultOptions() PURE_VIRTUAL(IGeometryProcessing_MeshAutoUV::ConstructDefaultOptions, return FOptions(); );

	virtual void GenerateUVs(FMeshDescription& InOutMesh, const FOptions& Options, FResults& ResultsOut) PURE_VIRTUAL(IGeometryProcessing_MeshAutoUV::GenerateUVs,);

	// Modular feature name to register for retrieval during runtime
	static const FName GetModularFeatureName()
	{
		return TEXT("GeometryProcessing_MeshAutoUV");
	}
};
