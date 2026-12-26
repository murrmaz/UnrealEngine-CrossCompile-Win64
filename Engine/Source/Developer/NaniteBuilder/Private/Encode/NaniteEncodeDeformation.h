// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"

namespace Nanite
{

class FClusterDAG;

/**
 * Builds FCluster::DeformationData for every cluster with data a runtime deformation reads besides its vertices: the cloth mapping
 * (FCluster::ClothData) and, when the mesh has a deformation UV channel (FClusterDAG::DeformationUVChannel), the UV rectangles of the
 * cluster's groups. See NaniteEncodeDeformation.cpp for the layout.
 * Must run after BuildClothData and before encoding infos are calculated. PositionPrecision: of the quantized positions, which the
 * edge lengths it stores are of.
 */
void BuildDeformationData( FClusterDAG& ClusterDAG, int32 PositionPrecision );

} // namespace Nanite
