// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "NaniteEncodeDeformation.h"

#include "Cluster.h"
#include "ClusterDAG.h"
#include "Math/Box2D.h"
#include "Math/Float16.h"
#include "NaniteDefinitions.h"
#include "RenderAssetsLogs.h"

/*
 * Deformation data block, one per cluster with any, in the page's DeformationData section (dword aligned). The cluster header holds its
 * dword offset from the page start (PackedClusterBits::SetDeformationDataOffset), 0 without a block.
 *
 *   Dword 0:	Contents : 8 (NANITE_DEFORMATION_DATA_*) | ClothDataOffset : 8 (dwords from the block start, 0 without cloth data)
 *   With NANITE_DEFORMATION_DATA_UV_RECTS, 2 dwords, each MinU : 8 | MinV : 8 | MaxU : 8 | MaxV : 8 in 1/255ths of the 0 to 1 range of
 *   the mesh's deformation UV channel, rounded outward:
 *				the rectangle of the group the cluster was generated from (its own UVs for a leaf cluster)
 *				the rectangle of the group the cluster is a child of (everything for a cluster without one)
 *   and 1 dword, two half floats: the edge length of the first of those groups in the low word, of the second in the high word
 *   With NANITE_DEFORMATION_DATA_CLOTH: the cloth data (NaniteEncodeCloth.cpp)
 *
 * The rectangles bound where in a UV space deformation field (the Nanite deformation atlas) a cluster group reads. Like LOD bounds, a
 * group's rectangle encloses those of the groups its children were generated from, and the clusters generated from a group share it: a
 * group and its parent can add a term to their LOD error from the field over their rectangles and still agree on what is drawn.
 *
 * A group's edge length is the longest triangle edge of the clusters generated from it: the size of the triangles the group is drawn
 * with, which is what the error of drawing a curved field with them grows with. It follows the same rules as the rectangles.
 *
 * The mesh also gets the size of the tile it needs in the atlas, in the Nanite resource flags: see GetDeformationTileSizeLog2.
 */

namespace Nanite
{

static FBox2f GetClusterUVBounds( const FCluster& Cluster, uint32 UVChannel )
{
	FBox2f Bounds( ForceInit );
	for( uint32 VertIndex = 0; VertIndex < Cluster.Verts.Num(); VertIndex++ )
	{
		Bounds += Cluster.Verts.GetUVs( VertIndex )[ UVChannel ];
	}
	return Bounds;
}

static uint32 PackUVRect( const FBox2f& Rect )
{
	if( !Rect.bIsValid )
	{
		// Nothing bounds the group: everything
		return 0xFFFF0000u;
	}

	const auto RoundDown	= []( float Value ) { return (uint32)FMath::Clamp( FMath::FloorToInt32( Value * 255.0f ), 0, 255 ); };
	const auto RoundUp		= []( float Value ) { return (uint32)FMath::Clamp( FMath::CeilToInt32( Value * 255.0f ), 0, 255 ); };

	return RoundDown( Rect.Min.X ) | ( RoundDown( Rect.Min.Y ) << 8 ) | ( RoundUp( Rect.Max.X ) << 16 ) | ( RoundUp( Rect.Max.Y ) << 24 );
}

// The UVs a cluster covers in the channel. Everything for a cluster without triangles or without the channel (curves, voxels), which the
// field has nothing to tell apart.
static FBox2f GetClusterUVRect( const FCluster& Cluster, uint32 UVChannel )
{
	return Cluster.NumTris > 0 && Cluster.Verts.Format.NumTexCoords > UVChannel
		? GetClusterUVBounds( Cluster, UVChannel )
		: FBox2f( FVector2f::ZeroVector, FVector2f::UnitVector );
}

// Log2 of the tile size at which a texel of the Nanite deformation atlas is a fraction of a typical triangle edge of the mesh, 0 when the
// mesh has no triangles to tell by. The deltas in the atlas are linear over the triangles of the mesh they are drawn from, the ones the
// clusters were built from: texels much smaller than those triangles hold nothing more, and a tile takes memory by its area.
static uint32 GetDeformationTileSizeLog2( const FClusterDAG& ClusterDAG, uint32 UVChannel )
{
	// Bilinear filtering rounds a crease between two triangles over a texel, and takes that share of an edge off the peak of a delta
	// that only one vertex has
	constexpr float TexelsPerEdge = 8.0f;
	constexpr int32 MinTileSizeLog2 = 6;
	constexpr int32 MaxTileSizeLog2 = 12;

	TArray< float > UVEdgeLengths;
	for( const FCluster& Cluster : ClusterDAG.Clusters )
	{
		// Generated clusters have the larger triangles of a simplified mesh
		if( Cluster.GeneratingGroupIndex != MAX_uint32 || Cluster.Verts.Format.NumTexCoords <= UVChannel )
		{
			continue;
		}

		for( uint32 TriIndex = 0; TriIndex < Cluster.NumTris; TriIndex++ )
		{
			const FVector2f UV0 = Cluster.Verts.GetUVs( Cluster.Indexes[ TriIndex * 3 + 0 ] )[ UVChannel ];
			const FVector2f UV1 = Cluster.Verts.GetUVs( Cluster.Indexes[ TriIndex * 3 + 1 ] )[ UVChannel ];
			const FVector2f UV2 = Cluster.Verts.GetUVs( Cluster.Indexes[ TriIndex * 3 + 2 ] )[ UVChannel ];
			// Triangles without an area in the channel (unmapped ones share a point) say nothing of the ones the atlas is drawn from
			for( const float UVEdgeLength : { FVector2f::Distance( UV0, UV1 ), FVector2f::Distance( UV1, UV2 ), FVector2f::Distance( UV2, UV0 ) } )
			{
				if( UVEdgeLength > UE_SMALL_NUMBER )
				{
					UVEdgeLengths.Add( UVEdgeLength );
				}
			}
		}
	}

	if( UVEdgeLengths.IsEmpty() )
	{
		return 0;
	}

	UVEdgeLengths.Sort();
	const float MedianUVEdgeLength = UVEdgeLengths[ UVEdgeLengths.Num() / 2 ];

	return (uint32)FMath::Clamp( FMath::RoundToInt32( FMath::Log2( TexelsPerEdge / MedianUVEdgeLength ) ), MinTileSizeLog2, MaxTileSizeLog2 );
}

// The longest triangle edge of the cluster as it is encoded. Cluster.EdgeLength is of the positions before they were quantized, which
// moves each vertex by up to half a step along every axis.
static float GetClusterEdgeLength( const FCluster& Cluster, float PositionStep )
{
	return FMath::Abs( Cluster.EdgeLength ) + UE_SQRT_3 * PositionStep;
}

// A half float holds an edge length as a bound: one past its range stays finite.
static uint32 PackEdgeLength( float EdgeLength )
{
	return FFloat16( FMath::Min( EdgeLength, FFloat16::MaxF16Float ) ).Encoded;
}

void BuildDeformationData( FClusterDAG& ClusterDAG, int32 PositionPrecision )
{
	const float PositionStep = FMath::Exp2( -(float)PositionPrecision );
	TArray< FCluster >& Clusters = ClusterDAG.Clusters;

	// Group rectangles. Groups are created level by level, so the groups a group's children were generated from precede it.
	TArray< FBox2f > GroupUVRects;
	const bool bHasUVRects = ClusterDAG.DeformationUVChannel != INDEX_NONE;
	if( bHasUVRects )
	{
		const uint32 UVChannel = (uint32)ClusterDAG.DeformationUVChannel;

		GroupUVRects.Init( FBox2f( ForceInit ), ClusterDAG.Groups.Num() );

		// Simplification places vertices where it finds best, which can take a generated cluster's UVs past those of the clusters it was
		// simplified from: its group's rectangle includes them.
		for( const FCluster& Cluster : Clusters )
		{
			if( Cluster.GeneratingGroupIndex != MAX_uint32 )
			{
				GroupUVRects[ Cluster.GeneratingGroupIndex ] += GetClusterUVRect( Cluster, UVChannel );
			}
		}

		for( int32 GroupIndex = 0; GroupIndex < ClusterDAG.Groups.Num(); GroupIndex++ )
		{
			FBox2f& GroupUVRect = GroupUVRects[ GroupIndex ];
			for( const FClusterRef& Child : ClusterDAG.Groups[ GroupIndex ].Children )
			{
				// Assembly instances reference another part's clusters, which aren't in this group's UV space
				if( Child.IsInstance() )
				{
					continue;
				}

				const FCluster& Cluster = Child.GetCluster( ClusterDAG );
				if( Cluster.GeneratingGroupIndex == MAX_uint32 )
				{
					GroupUVRect += GetClusterUVRect( Cluster, UVChannel );
				}
				else
				{
					check( Cluster.GeneratingGroupIndex < (uint32)GroupIndex );
					GroupUVRect += GroupUVRects[ Cluster.GeneratingGroupIndex ];
				}
			}
		}
	}

	// Group edge lengths, by the rules of the rectangles
	TArray< float > GroupEdgeLengths;
	ClusterDAG.DeformationEdgeLengthRatio = 0.0f;
	if( bHasUVRects )
	{
		GroupEdgeLengths.Init( 0.0f, ClusterDAG.Groups.Num() );
		for( const FCluster& Cluster : Clusters )
		{
			if( Cluster.GeneratingGroupIndex != MAX_uint32 )
			{
				float& GroupEdgeLength = GroupEdgeLengths[ Cluster.GeneratingGroupIndex ];
				GroupEdgeLength = FMath::Max( GroupEdgeLength, GetClusterEdgeLength( Cluster, PositionStep ) );
			}
		}

		for( int32 GroupIndex = 0; GroupIndex < ClusterDAG.Groups.Num(); GroupIndex++ )
		{
			float& GroupEdgeLength = GroupEdgeLengths[ GroupIndex ];
			for( const FClusterRef& Child : ClusterDAG.Groups[ GroupIndex ].Children )
			{
				if( Child.IsInstance() )
				{
					continue;
				}

				const FCluster& Cluster = Child.GetCluster( ClusterDAG );
				GroupEdgeLength = FMath::Max( GroupEdgeLength, Cluster.GeneratingGroupIndex != MAX_uint32
					? GroupEdgeLengths[ Cluster.GeneratingGroupIndex ]
					: GetClusterEdgeLength( Cluster, PositionStep ) );
			}

			// Hierarchy nodes bound the edge lengths below them by this ratio and their own LOD bounds, which enclose the group's
			const float LODRadius = ClusterDAG.Groups[ GroupIndex ].LODBounds.W;
			if( LODRadius > UE_SMALL_NUMBER )
			{
				ClusterDAG.DeformationEdgeLengthRatio = FMath::Max( ClusterDAG.DeformationEdgeLengthRatio, GroupEdgeLength / LODRadius );
			}
		}

		// The edge lengths are stored as half floats, which round to the nearest
		ClusterDAG.DeformationEdgeLengthRatio *= 1.01f;
	}

	ClusterDAG.DeformationTileSizeLog2 = bHasUVRects ? GetDeformationTileSizeLog2( ClusterDAG, (uint32)ClusterDAG.DeformationUVChannel ) : 0;

	uint32 NumBlocks = 0;
	uint32 NumUVRectBlocks = 0;
	uint32 NumDwords = 0;

	for( FCluster& Cluster : Clusters )
	{
		TArray< uint32 >& Data = Cluster.DeformationData;
		Data.Reset();

		// Every cluster of the mesh has rectangles, so that a group and the clusters around it never disagree on having them
		const bool bHasCloth = !Cluster.ClothData.IsEmpty();
		const bool bClusterHasUVRects = bHasUVRects;
		if( !bHasCloth && !bClusterHasUVRects )
		{
			continue;
		}

		uint32 Contents = 0;
		Data.Add( 0 );

		if( bClusterHasUVRects )
		{
			const uint32 UVChannel = (uint32)ClusterDAG.DeformationUVChannel;
			const FBox2f OwnUVRect = Cluster.GeneratingGroupIndex != MAX_uint32
				? GroupUVRects[ Cluster.GeneratingGroupIndex ]
				: GetClusterUVRect( Cluster, UVChannel );
			const FBox2f ParentUVRect = Cluster.GroupIndex != MAX_uint32 ? GroupUVRects[ Cluster.GroupIndex ] : FBox2f( ForceInit );

			const float OwnEdgeLength = Cluster.GeneratingGroupIndex != MAX_uint32
				? GroupEdgeLengths[ Cluster.GeneratingGroupIndex ]
				: GetClusterEdgeLength( Cluster, PositionStep );
			const float ParentEdgeLength = Cluster.GroupIndex != MAX_uint32 ? GroupEdgeLengths[ Cluster.GroupIndex ] : OwnEdgeLength;

			// A leaf cluster is drawn with its own triangles: nodes have to bound those as well
			if( Cluster.GeneratingGroupIndex == MAX_uint32 && Cluster.LODBounds.W > UE_SMALL_NUMBER )
			{
				ClusterDAG.DeformationEdgeLengthRatio = FMath::Max( ClusterDAG.DeformationEdgeLengthRatio, 1.01f * OwnEdgeLength / Cluster.LODBounds.W );
			}

			Contents |= NANITE_DEFORMATION_DATA_UV_RECTS;
			Data.Add( PackUVRect( OwnUVRect ) );
			Data.Add( PackUVRect( ParentUVRect ) );
			Data.Add( PackEdgeLength( OwnEdgeLength ) | ( PackEdgeLength( ParentEdgeLength ) << 16 ) );
			NumUVRectBlocks++;
		}

		uint32 ClothDataOffset = 0;
		if( bHasCloth )
		{
			Contents |= NANITE_DEFORMATION_DATA_CLOTH;
			ClothDataOffset = Data.Num();
			Data.Append( Cluster.ClothData );
		}

		check( ClothDataOffset < 256 );
		Data[0] = Contents | ( ClothDataOffset << 8 );

		NumBlocks++;
		NumDwords += Data.Num();
	}

	if( NumUVRectBlocks > 0 )
	{
		UE_LOGF( LogStaticMesh, Display, "Nanite deformation: '%ls' %u of %d clusters have deformation data (%u with UV rectangles), %.1f KB, atlas tile of %u texels",
			*ClusterDAG.DebugName, NumBlocks, Clusters.Num(), NumUVRectBlocks, double( NumDwords ) * 4.0 / 1024.0,
			ClusterDAG.DeformationTileSizeLog2 > 0 ? 1u << ClusterDAG.DeformationTileSizeLog2 : 0u );
	}
}

} // namespace Nanite
