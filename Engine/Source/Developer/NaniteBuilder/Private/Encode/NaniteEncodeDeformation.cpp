// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "NaniteEncodeDeformation.h"

#include "Cluster.h"
#include "ClusterDAG.h"
#include "Math/Box2D.h"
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
 *   With NANITE_DEFORMATION_DATA_CLOTH: the cloth data (NaniteEncodeCloth.cpp)
 *
 * The rectangles bound where in a UV space deformation field (the Nanite deformation atlas) a cluster group reads. Like LOD bounds, a
 * group's rectangle encloses those of the groups its children were generated from, and the clusters generated from a group share it: a
 * group and its parent can add a term to their LOD error from the field over their rectangles and still agree on what is drawn.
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

void BuildDeformationData( FClusterDAG& ClusterDAG )
{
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

			Contents |= NANITE_DEFORMATION_DATA_UV_RECTS;
			Data.Add( PackUVRect( OwnUVRect ) );
			Data.Add( PackUVRect( ParentUVRect ) );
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
		UE_LOGF( LogStaticMesh, Display, "Nanite deformation: '%ls' %u of %d clusters have deformation data (%u with UV rectangles), %.1f KB",
			*ClusterDAG.DebugName, NumBlocks, Clusters.Num(), NumUVRectBlocks, double( NumDwords ) * 4.0 / 1024.0 );
	}
}

} // namespace Nanite
