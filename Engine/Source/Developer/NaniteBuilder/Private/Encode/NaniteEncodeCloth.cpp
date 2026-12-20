// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "NaniteEncodeCloth.h"

#include "Async/ParallelFor.h"
#include "Cluster.h"
#include "ClusterDAG.h"
#include "Math/Float16.h"
#include "Algo/BinarySearch.h"
#include "TriangleUtil.h"
#include "RenderAssetsLogs.h"

/*
 * Cloth data block, one per cluster with cloth vertices, in the page's ClothData section (dword aligned):
 *
 *   Dword 0:	NumPaletteTris - 1 : 8 | IndexBits : 4 | BaryBits : 4 | OffsetBits : 4 | WidePalette : 1 | ExtrapolationMargin : 11
 *				ExtrapolationMargin: for bounds, how far vertices can be from their simulation triangle beyond the offset (mappings can
 *				extrapolate outside it, which also lengthens the interpolated offset direction), at rest, in NANITE_CLOTH_NODE_MARGIN_UNIT;
 *				NANITE_CLOTH_EXTRAPOLATION_MARGIN_UNBOUNDED if larger. An estimate: the extrapolation grows as the triangle stretches.
 *   Dword 1:	BaryMin : fp16 | BaryMax : fp16 (rounded outward; vertices outside the sim mesh extrapolate, as in the classic mapping)
 *   Dword 2:	OffsetMin : fp16 | OffsetMax : fp16
 *   Dword 3:	PaletteBase: the palette's first simulation triangle
 *   Palette:	NumPaletteTris simulation triangles, in the simulation triangle space shared by the clothing assets bound to the mesh (their
 *				finest simulation meshes concatenated in clothing asset order): 16-bit offsets from PaletteBase, 2 per dword, or with
 *				WidePalette 32-bit indices
 *   Vertices:	NumVerts x W bits, W = IndexBits + 2 * BaryBits + OffsetBits, vertex i at bit i * W, LSB first:
 *				LocalTri : IndexBits | B1 : BaryBits | B2 : BaryBits | Offset : OffsetBits
 *				LocalTri >= NumPaletteTris: the vertex isn't cloth (it follows skinning)
 *
 * Decode: Value = Min + q * (Max - Min) / ((1 << Bits) - 1), b0 = 1 - b1 - b2,
 *         P = b0 * (X0 + d * N0) + b1 * (X1 + d * N1) + b2 * (X2 + d * N2)
 * with (X, N) the rest pose (or, at runtime, the current pose) of the sim triangle Palette[LocalTri]: the classic cloth mapping's
 * model (ClothingMeshUtils::GetPointBaryAndDistWithNormals), with the simulation's averaged vertex normals.
 */

namespace Nanite
{

static constexpr uint32 ClothMaxBits				= 15;
static constexpr uint32 ClothHeaderDwords			= 4;
static constexpr uint32 ClothMaxWalkSteps			= 64;
static constexpr uint32 ClothBindChunkSize			= 64;
static constexpr int32 ClothMaxSimTriangles			= 1 << 24;	// A vertex's sim triangle + 1 is a float attribute (FVertexArray::GetClothTriangle)

struct FClothVertexMapping
{
	uint32	SimTriangle = 0;
	float	B1 = 0.0f;
	float	B2 = 0.0f;
	float	Offset = 0.0f;
};

struct FClothClusterStats
{
	uint32	NumClusters = 0;
	uint32	NumVerts = 0;
	uint32	NumClothVerts = 0;
	uint32	NumDwords = 0;
	uint32	NumPaletteTris = 0;
	uint32	NumOverTolerance = 0;
	float	MaxError = 0.0f;
	double	SumError = 0.0;
	uint64	SumVertexBits = 0;
	uint32	NumWalked = 0;		// Cloth vertices mapped onto another sim triangle than their source vertex was bound to
	uint32	MaxWalkSteps = 0;

	// Diagnostics of the cluster (not summed)
	float	Tolerance = 0.0f;
	float	MaxSolveError = 0.0f;	// Before quantization
	float	MaxSimDistance = 0.0f;	// Distance to the closest sim triangle
	float	BaryRange[2] = {};
	float	OffsetRange[2] = {};
	uint32	Bits[3] = {};
	int32	MipLevel = 0;
};

// Appends a clothing asset's simulation mesh. An invalid one contributes no triangles (the runtime must do the same).
static bool AppendSimMesh( const FClothDomainInput& Input, FClothSimMesh& Out )
{
	const int32 NumVerts = Input.Positions.Num();
	const int32 NumTris = Input.Indices.Num() / 3;
	const uint32 FirstVert = Out.Positions.Num();
	const uint32 FirstTri = Out.Triangles.Num();

	bool bValid = NumVerts > 0 && NumTris > 0 && ( Input.Indices.Num() % 3 ) == 0;
	for( int32 Index = 0; bValid && Index < Input.Indices.Num(); Index++ )
	{
		bValid = Input.Indices[ Index ] < (uint32)NumVerts;
	}
	if( !bValid )
	{
		Out.DomainTriangles.Add( FUintVector2( FirstTri, 0 ) );
		return NumVerts == 0;
	}

	Out.Positions.Append( Input.Positions );
	Out.Triangles.Reserve( FirstTri + NumTris );
	for( int32 TriIndex = 0; TriIndex < NumTris; TriIndex++ )
	{
		const FUintVector3 Tri( FirstVert + Input.Indices[ TriIndex * 3 + 0 ], FirstVert + Input.Indices[ TriIndex * 3 + 1 ], FirstVert + Input.Indices[ TriIndex * 3 + 2 ] );
		Out.Triangles.Add( Tri );

		FBox3f Bounds( ForceInit );
		Bounds += Out.Positions[ Tri.X ];
		Bounds += Out.Positions[ Tri.Y ];
		Bounds += Out.Positions[ Tri.Z ];
		Out.TriangleBounds.Add( Bounds );
	}

	// Averaged unit triangle normals, as the classic cloth binding computes them (ClothingMeshUtils::ClothMeshDesc::ComputeAveragedNormals),
	// negated like GetPointBaryAndDistWithNormals does: that's the convention of the simulation's normals (Chaos negates its particle normals),
	// which don't follow the asset's stored normals. The runtime rest pose computes them the same way.
	Out.Normals.AddZeroed( NumVerts );
	for( int32 TriIndex = 0; TriIndex < NumTris; TriIndex++ )
	{
		const FUintVector3& Tri = Out.Triangles[ FirstTri + TriIndex ];
		FVector3f N = ( Out.Positions[ Tri.Y ] - Out.Positions[ Tri.X ] ) ^ ( Out.Positions[ Tri.Z ] - Out.Positions[ Tri.X ] );
		if( N.Normalize() )
		{
			Out.Normals[ Tri.X ] += N;
			Out.Normals[ Tri.Y ] += N;
			Out.Normals[ Tri.Z ] += N;
		}
	}
	for( int32 VertIndex = FirstVert; VertIndex < Out.Normals.Num(); VertIndex++ )
	{
		FVector3f& N = Out.Normals[ VertIndex ];
		if( !N.Normalize() )
		{
			N = -FVector3f::XAxisVector;	// The classic binding's fallback, negated like the normals
		}
	}

	Out.DomainTriangles.Add( FUintVector2( FirstTri, NumTris ) );
	return true;
}

void BuildClothSimMesh( TConstArrayView< FClothDomainInput > Domains, const FString& DebugName, FClothSimMesh& Out )
{
	Out = FClothSimMesh();
	for( int32 Domain = 0; Domain < Domains.Num(); Domain++ )
	{
		if( !AppendSimMesh( Domains[ Domain ], Out ) )
		{
			UE_LOGF( LogStaticMesh, Warning, "Nanite cloth: '%ls' clothing asset %d has an invalid simulation mesh (%d verts, %d tris); its vertices stay skinned.",
				*DebugName, Domain, Domains[ Domain ].Positions.Num(), Domains[ Domain ].Indices.Num() / 3 );
		}
	}

	if( Out.Triangles.Num() >= ClothMaxSimTriangles )
	{
		UE_LOGF( LogStaticMesh, Warning, "Nanite cloth: '%ls' has %d simulation triangles, the limit is %d; its cloth stays skinned.",
			*DebugName, Out.Triangles.Num(), ClothMaxSimTriangles - 1 );
		Out = FClothSimMesh();
		return;
	}

	// The triangles around each vertex, for walking the mesh
	Out.VertexTriangleOffsets.SetNumZeroed( Out.Positions.Num() + 1 );
	for( const FUintVector3& Tri : Out.Triangles )
	{
		Out.VertexTriangleOffsets[ Tri.X + 1 ]++;
		Out.VertexTriangleOffsets[ Tri.Y + 1 ]++;
		Out.VertexTriangleOffsets[ Tri.Z + 1 ]++;
	}
	for( int32 VertIndex = 0; VertIndex < Out.Positions.Num(); VertIndex++ )
	{
		Out.VertexTriangleOffsets[ VertIndex + 1 ] += Out.VertexTriangleOffsets[ VertIndex ];
	}

	TArray< uint32 > Fill( Out.VertexTriangleOffsets.GetData(), Out.Positions.Num() );
	Out.VertexTriangles.SetNumUninitialized( Out.Triangles.Num() * 3 );
	for( int32 TriIndex = 0; TriIndex < Out.Triangles.Num(); TriIndex++ )
	{
		const FUintVector3& Tri = Out.Triangles[ TriIndex ];
		Out.VertexTriangles[ Fill[ Tri.X ]++ ] = TriIndex;
		Out.VertexTriangles[ Fill[ Tri.Y ]++ ] = TriIndex;
		Out.VertexTriangles[ Fill[ Tri.Z ]++ ] = TriIndex;
	}
}

// Whether P's closest point on the triangle is strictly inside it: its projection onto the triangle's plane is
static bool ProjectsInsideTriangle( const FVector3f& P, const FVector3f& A, const FVector3f& B, const FVector3f& C )
{
	const FVector3f Edge01 = B - A;
	const FVector3f Edge02 = C - A;
	const FVector3f Origin = P - A;

	// Barycentrics of the projection, scaled by the squared normal length
	const FVector3f Normal = Edge01 ^ Edge02;
	const float S = Normal | ( Origin ^ Edge02 );
	const float T = Normal | ( Edge01 ^ Origin );
	return S > 0.0f && T > 0.0f && S + T < ( Normal | Normal );
}

static float TriangleDistSquared( const FClothSimMesh& Sim, uint32 SimTriangle, const FVector3f& P )
{
	const FUintVector3& Tri = Sim.Triangles[ SimTriangle ];
	return DistSqrPointTriangle( P, Sim.Positions[ Tri.X ], Sim.Positions[ Tri.Y ], Sim.Positions[ Tri.Z ] );
}

static float TriangleDistSquared( const FClothSimMesh& Sim, uint32 SimTriangle, const FVector3f& P, bool& bOutInside )
{
	const FUintVector3& Tri = Sim.Triangles[ SimTriangle ];
	bOutInside = ProjectsInsideTriangle( P, Sim.Positions[ Tri.X ], Sim.Positions[ Tri.Y ], Sim.Positions[ Tri.Z ] );
	return DistSqrPointTriangle( P, Sim.Positions[ Tri.X ], Sim.Positions[ Tri.Y ], Sim.Positions[ Tri.Z ] );
}

static float BoxDistSquared( const FBox3f& A, const FBox3f& B )
{
	const float GapX = FMath::Max3( A.Min.X - B.Max.X, B.Min.X - A.Max.X, 0.0f );
	const float GapY = FMath::Max3( A.Min.Y - B.Max.Y, B.Min.Y - A.Max.Y, 0.0f );
	const float GapZ = FMath::Max3( A.Min.Z - B.Max.Z, B.Min.Z - A.Max.Z, 0.0f );
	return GapX * GapX + GapY * GapY + GapZ * GapZ;
}

static FVector3f EvaluateMapping( const FClothSimMesh& Sim, uint32 SimTriangle, float B1, float B2, float Offset )
{
	const FUintVector3& Tri = Sim.Triangles[ SimTriangle ];
	const float B0 = 1.0f - B1 - B2;
	const FVector3f X = B0 * Sim.Positions[ Tri.X ] + B1 * Sim.Positions[ Tri.Y ] + B2 * Sim.Positions[ Tri.Z ];
	const FVector3f N = B0 * Sim.Normals[ Tri.X ] + B1 * Sim.Normals[ Tri.Y ] + B2 * Sim.Normals[ Tri.Z ];
	return X + Offset * N;
}

static double Det3( const FVector3d& A, const FVector3d& B, const FVector3d& C )
{
	return A | ( B ^ C );
}

// Solves P = sum(b_i * (X_i + d * N_i)) for (b1, b2, d) with damped Newton steps, from the projection onto the triangle plane.
// Returns the remaining distance to P (0 when solved).
static float SolveMapping( const FClothSimMesh& Sim, uint32 SimTriangle, const FVector3f& P, FClothVertexMapping& Out )
{
	const FUintVector3& Tri = Sim.Triangles[ SimTriangle ];
	const FVector3d X0 = FVector3d( Sim.Positions[ Tri.X ] );
	const FVector3d E1 = FVector3d( Sim.Positions[ Tri.Y ] ) - X0;
	const FVector3d E2 = FVector3d( Sim.Positions[ Tri.Z ] ) - X0;
	const FVector3d N0 = FVector3d( Sim.Normals[ Tri.X ] );
	const FVector3d DN1 = FVector3d( Sim.Normals[ Tri.Y ] ) - N0;
	const FVector3d DN2 = FVector3d( Sim.Normals[ Tri.Z ] ) - N0;
	const FVector3d Target = FVector3d( P );

	const auto Residual = [&]( double B1, double B2, double D )
	{
		return X0 + B1 * E1 + B2 * E2 + D * ( N0 + B1 * DN1 + B2 * DN2 ) - Target;
	};

	// Start from the projection onto the triangle plane, with the offset along the triangle normal
	double B1 = 1.0 / 3.0;
	double B2 = 1.0 / 3.0;
	double D = 0.0;
	{
		const FVector3d Face = E1 ^ E2;
		const double Det = Det3( E1, E2, Face );
		if( FMath::Abs( Det ) > 1e-30 )
		{
			const FVector3d R = Target - X0;
			B1 = Det3( R, E2, Face ) / Det;
			B2 = Det3( E1, R, Face ) / Det;
			const FVector3d N = N0 + B1 * DN1 + B2 * DN2;
			const double NdotFace = N | Face.GetSafeNormal();
			D = FMath::Abs( NdotFace ) > 1e-3 ? Det3( E1, E2, R ) / Det * Face.Size() / NdotFace : 0.0;
		}
	}

	FVector3d F = Residual( B1, B2, D );
	double Error = F.Size();

	for( int32 Iteration = 0; Iteration < 32 && Error > 1e-7; Iteration++ )
	{
		// Jacobian columns: dF/db1, dF/db2, dF/dd
		const FVector3d C1 = E1 + D * DN1;
		const FVector3d C2 = E2 + D * DN2;
		const FVector3d C3 = N0 + B1 * DN1 + B2 * DN2;
		const double Det = Det3( C1, C2, C3 );
		if( FMath::Abs( Det ) < 1e-30 )
		{
			break;
		}

		const double StepB1 = Det3( F, C2, C3 ) / Det;
		const double StepB2 = Det3( C1, F, C3 ) / Det;
		const double StepD  = Det3( C1, C2, F ) / Det;

		// Backtrack until the step reduces the residual
		double Scale = 1.0;
		bool bImproved = false;
		for( int32 Halving = 0; Halving < 12; Halving++, Scale *= 0.5 )
		{
			const double NewB1 = B1 - Scale * StepB1;
			const double NewB2 = B2 - Scale * StepB2;
			const double NewD  = D  - Scale * StepD;
			const FVector3d NewF = Residual( NewB1, NewB2, NewD );
			const double NewError = NewF.Size();
			if( NewError < Error )
			{
				B1 = NewB1;
				B2 = NewB2;
				D = NewD;
				F = NewF;
				Error = NewError;
				bImproved = true;
				break;
			}
		}

		if( !bImproved )
		{
			break;
		}
	}

	Out.SimTriangle = SimTriangle;
	Out.B1 = (float)B1;
	Out.B2 = (float)B2;
	Out.Offset = (float)D;
	return (float)Error;
}

// How far a mapping extrapolates outside its sim triangle: 0 inside, else the largest negative barycentric
static float GetExtrapolation( const FClothVertexMapping& Mapping )
{
	return FMath::Max( FMath::Max3( -Mapping.B1, -Mapping.B2, Mapping.B1 + Mapping.B2 - 1.0f ), 0.0f );
}

using FClothCandidates = TArray< TPair< float, uint32 >, TInlineAllocator< 32 > >;	// Squared distance to the vertex, sim triangle

// Among candidate sim triangles about as close as the closest one, the solved mapping that extrapolates the least: extrapolation amplifies
// the sim triangle's deformation. Unsolved mappings are only used when none solves.
static FClothVertexMapping SolveBestMapping( const FClothSimMesh& Sim, FClothCandidates& Candidates, const FVector3f& P )
{
	constexpr int32 MaxSolves = 16;
	constexpr float SolvedError = 1e-3f;

	Candidates.Sort();	// Closest first, then by triangle index: deterministic

	FClothVertexMapping Best;
	float BestExtrapolation = MAX_flt;
	float BestError = MAX_flt;
	for( int32 i = 0; i < FMath::Min( Candidates.Num(), MaxSolves ); i++ )
	{
		FClothVertexMapping Mapping;
		const float Error = SolveMapping( Sim, Candidates[i].Value, P, Mapping );
		const bool bSolved = Error <= SolvedError;
		const bool bBestSolved = BestError <= SolvedError;
		const float Extrapolation = GetExtrapolation( Mapping );

		const bool bBetter = bSolved
			? ( !bBestSolved || Extrapolation < BestExtrapolation )
			: ( !bBestSolved && Error < BestError );
		if( bBetter )
		{
			Best = Mapping;
			BestExtrapolation = Extrapolation;
			BestError = Error;
		}

		if( BestError <= SolvedError && BestExtrapolation == 0.0f )
		{
			break;
		}
	}
	return Best;
}

// Maps P from scratch onto its clothing asset's sim mesh. Candidates: all its sim triangles, ordered by a lower bound of their distance to P.
static FClothVertexMapping FindClosestMapping( const FClothSimMesh& Sim, TConstArrayView< TPair< float, uint32 > > Candidates, const FVector3f& P )
{
	float BestDist2 = MAX_flt;
	uint32 BestTri = Candidates[0].Value;
	for( const TPair< float, uint32 >& Candidate : Candidates )
	{
		if( Candidate.Key > BestDist2 )
		{
			break;
		}
		const float Dist2 = TriangleDistSquared( Sim, Candidate.Value, P );
		if( Dist2 < BestDist2 || ( Dist2 == BestDist2 && Candidate.Value < BestTri ) )
		{
			BestDist2 = Dist2;
			BestTri = Candidate.Value;
		}
	}

	const float MaxCandidateDist = FMath::Sqrt( BestDist2 ) * 1.5f + 0.1f;
	const float MaxCandidateDist2 = MaxCandidateDist * MaxCandidateDist;

	FClothCandidates InRange;
	for( const TPair< float, uint32 >& Candidate : Candidates )
	{
		if( Candidate.Key > MaxCandidateDist2 )
		{
			break;
		}
		const float Dist2 = TriangleDistSquared( Sim, Candidate.Value, P );
		if( Dist2 <= MaxCandidateDist2 )
		{
			InRange.Emplace( Dist2, Candidate.Value );
		}
	}
	if( InRange.IsEmpty() )
	{
		// Only when no distance is finite: stay within the clothing asset's triangles
		InRange.Emplace( BestDist2, BestTri );
	}
	return SolveBestMapping( Sim, InRange, P );
}

// Walks the sim mesh from Start to the closest of the triangles sharing a vertex with the current one, while that gets strictly closer to P,
// until P's closest point is inside the current triangle or none is closer. Unlike a closest triangle search from scratch, it stays on
// Start's side of folds.
static uint32 WalkToClosestTriangle( const FClothSimMesh& Sim, uint32 Start, const FVector3f& P, float& OutDist2, uint32& OutSteps )
{
	uint32 Current = Start;
	bool bInside = false;
	float Dist2 = TriangleDistSquared( Sim, Current, P, bInside );

	uint32 Steps = 0;
	while( !bInside && Steps < ClothMaxWalkSteps )
	{
		uint32 Next = ~0u;
		bool bNextInside = false;
		float NextDist2 = MAX_flt;
		const FUintVector3& Tri = Sim.Triangles[ Current ];
		for( const uint32 Corner : { Tri.X, Tri.Y, Tri.Z } )
		{
			for( uint32 Entry = Sim.VertexTriangleOffsets[ Corner ]; Entry < Sim.VertexTriangleOffsets[ Corner + 1 ]; Entry++ )
			{
				const uint32 Neighbor = Sim.VertexTriangles[ Entry ];
				if( Neighbor == Current )
				{
					continue;
				}

				bool bNeighborInside;
				const float NeighborDist2 = TriangleDistSquared( Sim, Neighbor, P, bNeighborInside );
				if( NeighborDist2 < NextDist2 || ( NeighborDist2 == NextDist2 && Neighbor < Next ) )
				{
					Next = Neighbor;
					bNextInside = bNeighborInside;
					NextDist2 = NeighborDist2;
				}
			}
		}

		if( Next == ~0u || NextDist2 >= Dist2 * ( 1.0f - 1e-5f ) )
		{
			break;
		}
		Current = Next;
		bInside = bNextInside;
		Dist2 = NextDist2;
		Steps++;
	}

	OutDist2 = Dist2;
	OutSteps = Steps;
	return Current;
}

// Maps P onto the sim mesh from the sim triangle its source vertex was bound to: walks to the closest triangle from there, then solves among
// it and the triangles sharing a vertex with it that are about as close. Only depends on P and Start, so all copies of a vertex agree.
static FClothVertexMapping MapClothVertex( const FClothSimMesh& Sim, uint32 Start, const FVector3f& P, float& OutSimDistance, uint32& OutSteps )
{
	float Dist2;
	const uint32 Closest = WalkToClosestTriangle( Sim, Start, P, Dist2, OutSteps );
	OutSimDistance = FMath::Sqrt( Dist2 );

	const float MaxCandidateDist = OutSimDistance * 1.5f + 0.1f;
	const float MaxCandidateDist2 = MaxCandidateDist * MaxCandidateDist;

	FClothCandidates Candidates;
	Candidates.Emplace( Dist2, Closest );
	const FUintVector3& Tri = Sim.Triangles[ Closest ];
	for( const uint32 Corner : { Tri.X, Tri.Y, Tri.Z } )
	{
		for( uint32 Entry = Sim.VertexTriangleOffsets[ Corner ]; Entry < Sim.VertexTriangleOffsets[ Corner + 1 ]; Entry++ )
		{
			const uint32 Neighbor = Sim.VertexTriangles[ Entry ];
			if( Candidates.ContainsByPredicate( [Neighbor]( const TPair< float, uint32 >& Candidate ) { return Candidate.Value == Neighbor; } ) )
			{
				continue;
			}
			const float NeighborDist2 = TriangleDistSquared( Sim, Neighbor, P );
			if( NeighborDist2 <= MaxCandidateDist2 )
			{
				Candidates.Emplace( NeighborDist2, Neighbor );
			}
		}
	}
	return SolveBestMapping( Sim, Candidates, P );
}

void BindClothVertices( const FClothSimMesh& Sim, const FConstMeshBuildVertexView& Verts, TConstArrayView< uint32 > Indexes, TArray< int32 >& OutTriangles )
{
	const int32 NumVerts = Verts.Position.Num();
	OutTriangles.Init( INDEX_NONE, NumVerts );
	if( Sim.IsEmpty() || Verts.ClothDomain.Num() != NumVerts )
	{
		return;
	}

	// The referenced cloth vertices of each clothing asset
	TArray< TArray< uint32 > > DomainVerts;
	DomainVerts.SetNum( Sim.DomainTriangles.Num() );
	TBitArray<> Seen( false, NumVerts );
	for( const uint32 VertIndex : Indexes )
	{
		if( !Seen[ VertIndex ] )
		{
			Seen[ VertIndex ] = true;
			const int32 Domain = Verts.ClothDomain[ VertIndex ];
			if( Sim.DomainTriangles.IsValidIndex( Domain ) && Sim.DomainTriangles[ Domain ].Y > 0 )
			{
				DomainVerts[ Domain ].Add( VertIndex );
			}
		}
	}

	// Chunks of spatially close vertices (in Morton order) share a candidate triangle list ordered by distance to the chunk, for an exact
	// closest triangle search with early out. Each vertex's result doesn't depend on its chunk.
	struct FChunk
	{
		int32	Domain;
		int32	Begin;
		int32	End;
	};
	TArray< uint32 > Order;
	TArray< FChunk > Chunks;
	for( int32 Domain = 0; Domain < DomainVerts.Num(); Domain++ )
	{
		TArray< uint32 >& Vertices = DomainVerts[ Domain ];
		if( Vertices.IsEmpty() )
		{
			continue;
		}

		FBox3f Bounds( ForceInit );
		for( const uint32 VertIndex : Vertices )
		{
			Bounds += Verts.Position[ VertIndex ];
		}
		const FVector3f Scale = FVector3f( 1023.0f ) / ( Bounds.GetSize() ).ComponentMax( FVector3f( UE_SMALL_NUMBER ) );

		TArray< TPair< uint32, uint32 > > Keys;
		Keys.Reserve( Vertices.Num() );
		for( const uint32 VertIndex : Vertices )
		{
			const FVector3f Q = ( Verts.Position[ VertIndex ] - Bounds.Min ) * Scale;
			const uint32 Key =
				FMath::MortonCode3( (uint32)FMath::Clamp( Q.X, 0.0f, 1023.0f ) ) |
				FMath::MortonCode3( (uint32)FMath::Clamp( Q.Y, 0.0f, 1023.0f ) ) << 1 |
				FMath::MortonCode3( (uint32)FMath::Clamp( Q.Z, 0.0f, 1023.0f ) ) << 2;
			Keys.Emplace( Key, VertIndex );
		}
		Keys.Sort();

		for( int32 Begin = 0; Begin < Keys.Num(); Begin += ClothBindChunkSize )
		{
			Chunks.Add( { Domain, Order.Num() + Begin, Order.Num() + FMath::Min( Begin + (int32)ClothBindChunkSize, Keys.Num() ) } );
		}
		for( const TPair< uint32, uint32 >& Key : Keys )
		{
			Order.Add( Key.Value );
		}
	}

	ParallelFor( TEXT("NaniteBuild.BindClothVertices.PF"), Chunks.Num(), 1,
		[&]( int32 ChunkIndex )
		{
			const FChunk& Chunk = Chunks[ ChunkIndex ];

			FBox3f ChunkBounds( ForceInit );
			for( int32 i = Chunk.Begin; i < Chunk.End; i++ )
			{
				ChunkBounds += Verts.Position[ Order[i] ];
			}

			const FUintVector2 DomainTris = Sim.DomainTriangles[ Chunk.Domain ];
			TArray< TPair< float, uint32 > > Candidates;
			Candidates.Reserve( DomainTris.Y );
			for( uint32 TriIndex = DomainTris.X; TriIndex < DomainTris.X + DomainTris.Y; TriIndex++ )
			{
				Candidates.Emplace( BoxDistSquared( ChunkBounds, Sim.TriangleBounds[ TriIndex ] ), TriIndex );
			}
			Candidates.Sort();

			for( int32 i = Chunk.Begin; i < Chunk.End; i++ )
			{
				const uint32 VertIndex = Order[i];
				OutTriangles[ VertIndex ] = (int32)FindClosestMapping( Sim, Candidates, Verts.Position[ VertIndex ] ).SimTriangle;
			}
		} );
}

static uint32 QuantizeUnorm( float Value, float Min, float Max, uint32 NumBits )
{
	const uint32 MaxQ = ( 1u << NumBits ) - 1u;
	const float T = Max > Min ? ( Value - Min ) / ( Max - Min ) : 0.0f;
	return (uint32)FMath::Clamp( FMath::RoundToInt( T * (float)MaxQ ), 0, (int32)MaxQ );
}

static float DequantizeUnorm( uint32 Q, float Min, float Max, uint32 NumBits )
{
	return Min + (float)Q * ( ( Max - Min ) / (float)( ( 1u << NumBits ) - 1u ) );
}

static FFloat16 Float16RoundDown( float Value )
{
	FFloat16 Result( Value );
	if( Result.GetFloat() > Value )
	{
		Result.Encoded = Result.Encoded & 0x8000 ? Result.Encoded + 1 : ( Result.Encoded == 0 ? 0x8001 : Result.Encoded - 1 );
	}
	return Result;
}

static FFloat16 Float16RoundUp( float Value )
{
	FFloat16 Result( Value );
	if( Result.GetFloat() < Value )
	{
		Result.Encoded = Result.Encoded & 0x8000 ? ( Result.Encoded == 0x8000 ? 0x0001 : Result.Encoded - 1 ) : Result.Encoded + 1;
	}
	return Result;
}

static void BuildClusterClothData( FCluster& Cluster, const FClothSimMesh& Sim, float PositionStep, FClothClusterStats& Stats )
{
	const uint32 NumVerts = Cluster.Verts.Num();

	// Cloth vertices: those whose source vertex was bound to a sim triangle (FVertexArray::GetClothTriangle, the sim triangle + 1)
	TBitArray<> ClothVerts( false, NumVerts );
	TArray< FClothVertexMapping > Mappings;
	Mappings.SetNum( NumVerts );
	uint32 NumClothVerts = 0;
	for( uint32 VertIndex = 0; VertIndex < NumVerts; VertIndex++ )
	{
		const int32 Start = (int32)Cluster.Verts.GetClothTriangle( VertIndex ) - 1;	// A whole number (FVertexArray::Sanitize)
		if( !Sim.Triangles.IsValidIndex( Start ) )
		{
			continue;
		}
		ClothVerts[ VertIndex ] = true;
		NumClothVerts++;

		const FVector3f P = Cluster.Verts.GetPosition( VertIndex );
		float SimDistance;
		uint32 WalkSteps;
		const FClothVertexMapping& M = Mappings[ VertIndex ] = MapClothVertex( Sim, (uint32)Start, P, SimDistance, WalkSteps );

		Stats.NumWalked		+= M.SimTriangle != (uint32)Start ? 1 : 0;
		Stats.MaxWalkSteps	= FMath::Max( Stats.MaxWalkSteps, WalkSteps );
		Stats.MaxSolveError = FMath::Max( Stats.MaxSolveError, FVector3f::Distance( EvaluateMapping( Sim, M.SimTriangle, M.B1, M.B2, M.Offset ), P ) );
		Stats.MaxSimDistance = FMath::Max( Stats.MaxSimDistance, SimDistance );
	}

	if( NumClothVerts == 0 )
	{
		return;
	}

	// Palette of referenced sim triangles, plus a "not cloth" index when some vertices aren't cloth
	TArray< uint32 > Palette;
	for( uint32 VertIndex = 0; VertIndex < NumVerts; VertIndex++ )
	{
		if( ClothVerts[ VertIndex ] )
		{
			Palette.AddUnique( Mappings[ VertIndex ].SimTriangle );
		}
	}
	Palette.Sort();
	check( Palette.Num() > 0 && Palette.Num() <= 256 );

	const uint32 NumIndexValues = Palette.Num() + ( NumClothVerts < NumVerts ? 1u : 0u );
	const uint32 IndexBits = NumIndexValues > 1 ? FMath::CeilLogTwo( NumIndexValues ) : 0u;
	const uint32 PaletteBase = Palette[0];
	const bool bWidePalette = Palette.Last() - PaletteBase > MAX_uint16;

	// Ranges, over the cloth vertices
	float BaryMinF = MAX_flt, BaryMaxF = -MAX_flt, OffsetMinF = MAX_flt, OffsetMaxF = -MAX_flt;
	for( uint32 VertIndex = 0; VertIndex < NumVerts; VertIndex++ )
	{
		if( !ClothVerts[ VertIndex ] )
		{
			continue;
		}
		const FClothVertexMapping& Mapping = Mappings[ VertIndex ];
		BaryMinF	= FMath::Min3( BaryMinF, Mapping.B1, Mapping.B2 );
		BaryMaxF	= FMath::Max3( BaryMaxF, Mapping.B1, Mapping.B2 );
		OffsetMinF	= FMath::Min( OffsetMinF, Mapping.Offset );
		OffsetMaxF	= FMath::Max( OffsetMaxF, Mapping.Offset );
	}

	FFloat16 BaryMin16 = Float16RoundDown( BaryMinF );
	FFloat16 BaryMax16 = Float16RoundUp( BaryMaxF );
	if( BaryMax16.GetFloat() <= BaryMin16.GetFloat() )
	{
		BaryMax16 = Float16RoundUp( BaryMin16.GetFloat() + 1e-3f );
	}
	const float BaryMin = BaryMin16.GetFloat();
	const float BaryMax = BaryMax16.GetFloat();

	FFloat16 OffsetMin16 = Float16RoundDown( OffsetMinF );
	FFloat16 OffsetMax16 = Float16RoundUp( OffsetMaxF );
	if( OffsetMax16.GetFloat() <= OffsetMin16.GetFloat() )
	{
		OffsetMax16 = Float16RoundUp( OffsetMin16.GetFloat() + 1e-3f );
	}
	const float OffsetMin = OffsetMin16.GetFloat();
	const float OffsetMax = OffsetMax16.GetFloat();

	// Error tolerance: the position quantization step, or a fraction of the cluster's simplification error at coarser levels
	const float Tolerance = FMath::Max( PositionStep, 0.25f * Cluster.LODError );

	auto MaxErrorFor = [&]( uint32 BaryBits, uint32 OffsetBits, float* OutSumError )
	{
		float MaxError = 0.0f;
		double SumError = 0.0;
		for( uint32 VertIndex = 0; VertIndex < NumVerts; VertIndex++ )
		{
			if( !ClothVerts[ VertIndex ] )
			{
				continue;
			}
			const FClothVertexMapping& Mapping = Mappings[ VertIndex ];
			const float B1 = DequantizeUnorm( QuantizeUnorm( Mapping.B1, BaryMin, BaryMax, BaryBits ), BaryMin, BaryMax, BaryBits );
			const float B2 = DequantizeUnorm( QuantizeUnorm( Mapping.B2, BaryMin, BaryMax, BaryBits ), BaryMin, BaryMax, BaryBits );
			const float D  = DequantizeUnorm( QuantizeUnorm( Mapping.Offset, OffsetMin, OffsetMax, OffsetBits ), OffsetMin, OffsetMax, OffsetBits );
			const float Error = FVector3f::Distance( EvaluateMapping( Sim, Mapping.SimTriangle, B1, B2, D ), Cluster.Verts.GetPosition( VertIndex ) );
			MaxError = FMath::Max( MaxError, Error );
			SumError += Error;
		}
		if( OutSumError )
		{
			*OutSumError = (float)SumError;
		}
		return MaxError;
	};

	// Smallest barycentric width that fits most of the budget with an (almost) exact offset, then the smallest offset width
	uint32 BaryBits = 1;
	while( BaryBits < ClothMaxBits && MaxErrorFor( BaryBits, ClothMaxBits, nullptr ) > 0.75f * Tolerance )
	{
		BaryBits++;
	}
	uint32 OffsetBits = 1;
	while( OffsetBits < ClothMaxBits && MaxErrorFor( BaryBits, OffsetBits, nullptr ) > Tolerance )
	{
		OffsetBits++;
	}

	float SumError = 0.0f;
	const float MaxError = MaxErrorFor( BaryBits, OffsetBits, &SumError );

	// Encode
	const uint32 VertexBits = IndexBits + 2 * BaryBits + OffsetBits;
	const uint32 NumPaletteDwords = bWidePalette ? Palette.Num() : ( Palette.Num() + 1 ) / 2;
	const uint32 NumVertexDwords = ( NumVerts * VertexBits + 31 ) / 32;

	TArray< uint32 >& Data = Cluster.ClothData;
	Data.Reset();
	Data.SetNumZeroed( ClothHeaderDwords + NumPaletteDwords + NumVertexDwords );

	// Mappings can extrapolate outside their sim triangle, which the simulated bounds plus the offset don't cover
	float MaxExtrapolation = 0.0f;
	for( uint32 VertIndex = 0; VertIndex < NumVerts; VertIndex++ )
	{
		if( !ClothVerts[ VertIndex ] )
		{
			continue;
		}
		const FClothVertexMapping& Mapping = Mappings[ VertIndex ];
		const float B1 = DequantizeUnorm( QuantizeUnorm( Mapping.B1, BaryMin, BaryMax, BaryBits ), BaryMin, BaryMax, BaryBits );
		const float B2 = DequantizeUnorm( QuantizeUnorm( Mapping.B2, BaryMin, BaryMax, BaryBits ), BaryMin, BaryMax, BaryBits );
		const float B0 = 1.0f - B1 - B2;
		if( FMath::Min3( B0, B1, B2 ) < 0.0f )
		{
			const FUintVector3& Tri = Sim.Triangles[ Mapping.SimTriangle ];
			const FVector3f OnPlane = EvaluateMapping( Sim, Mapping.SimTriangle, B1, B2, 0.0f );
			const float Distance = FMath::Sqrt( DistSqrPointTriangle( OnPlane, Sim.Positions[ Tri.X ], Sim.Positions[ Tri.Y ], Sim.Positions[ Tri.Z ] ) );

			// The offset direction is interpolated from unit normals with the same weights: up to sum(|b|) long
			const float D = DequantizeUnorm( QuantizeUnorm( Mapping.Offset, OffsetMin, OffsetMax, OffsetBits ), OffsetMin, OffsetMax, OffsetBits );
			const float OffsetGrowth = FMath::Abs( D ) * ( FMath::Abs( B0 ) + FMath::Abs( B1 ) + FMath::Abs( B2 ) - 1.0f );

			MaxExtrapolation = FMath::Max( MaxExtrapolation, Distance + OffsetGrowth );
		}
	}
	const uint32 ExtrapolationMargin = (uint32)FMath::Min( FMath::CeilToFloat( MaxExtrapolation / NANITE_CLOTH_NODE_MARGIN_UNIT ), float( NANITE_CLOTH_EXTRAPOLATION_MARGIN_UNBOUNDED ) );

	Data[0] = ( Palette.Num() - 1 ) | ( IndexBits << 8 ) | ( BaryBits << 12 ) | ( OffsetBits << 16 ) | ( ( bWidePalette ? 1u : 0u ) << 20 ) | ( ExtrapolationMargin << 21 );
	Data[1] = uint32( BaryMin16.Encoded ) | ( uint32( BaryMax16.Encoded ) << 16 );
	Data[2] = uint32( OffsetMin16.Encoded ) | ( uint32( OffsetMax16.Encoded ) << 16 );
	Data[3] = PaletteBase;

	for( int32 i = 0; i < Palette.Num(); i++ )
	{
		if( bWidePalette )
		{
			Data[ ClothHeaderDwords + i ] = Palette[i];
		}
		else
		{
			Data[ ClothHeaderDwords + i / 2 ] |= ( Palette[i] - PaletteBase ) << ( ( i & 1 ) * 16 );
		}
	}

	uint32* VertexData = &Data[ ClothHeaderDwords + NumPaletteDwords ];
	auto WriteBits = [VertexData]( uint32 BitOffset, uint32 Value, uint32 NumBits )
	{
		for( uint32 Bit = 0; Bit < NumBits; Bit++ )
		{
			const uint32 Dst = BitOffset + Bit;
			VertexData[ Dst >> 5 ] |= ( ( Value >> Bit ) & 1u ) << ( Dst & 31 );
		}
	};

	for( uint32 VertIndex = 0; VertIndex < NumVerts; VertIndex++ )
	{
		uint32 BitOffset = VertIndex * VertexBits;
		if( !ClothVerts[ VertIndex ] )
		{
			WriteBits( BitOffset, Palette.Num(), IndexBits );	// Not cloth
			continue;
		}

		const FClothVertexMapping& Mapping = Mappings[ VertIndex ];
		const uint32 LocalTri = Algo::BinarySearch( Palette, Mapping.SimTriangle );

		WriteBits( BitOffset, LocalTri, IndexBits );																BitOffset += IndexBits;
		WriteBits( BitOffset, QuantizeUnorm( Mapping.B1, BaryMin, BaryMax, BaryBits ), BaryBits );				BitOffset += BaryBits;
		WriteBits( BitOffset, QuantizeUnorm( Mapping.B2, BaryMin, BaryMax, BaryBits ), BaryBits );				BitOffset += BaryBits;
		WriteBits( BitOffset, QuantizeUnorm( Mapping.Offset, OffsetMin, OffsetMax, OffsetBits ), OffsetBits );
	}

	Stats.NumClusters		= 1;
	Stats.NumVerts			= NumVerts;
	Stats.NumClothVerts		= NumClothVerts;
	Stats.NumDwords			= Data.Num();
	Stats.NumPaletteTris	= Palette.Num();
	Stats.NumOverTolerance	= MaxError > Tolerance ? 1 : 0;
	Stats.MaxError			= MaxError;
	Stats.SumError			= SumError;
	Stats.SumVertexBits		= uint64( NumVerts ) * VertexBits;
	Stats.Tolerance			= Tolerance;
	Stats.BaryRange[0] = BaryMinF;		Stats.BaryRange[1] = BaryMaxF;
	Stats.OffsetRange[0] = OffsetMinF;	Stats.OffsetRange[1] = OffsetMaxF;
	Stats.Bits[0] = IndexBits;	Stats.Bits[1] = BaryBits;	Stats.Bits[2] = OffsetBits;
	Stats.MipLevel			= Cluster.MipLevel;
}

void BuildClothData( FClusterDAG& ClusterDAG, int32 PositionPrecision )
{
	const FString& DebugName = ClusterDAG.DebugName;
	const FClothSimMesh& Sim = ClusterDAG.ClothSim;
	if( Sim.IsEmpty() )
	{
		return;
	}

	TArray< FCluster >& Clusters = ClusterDAG.Clusters;
	const float PositionStep = FMath::Exp2( -(float)PositionPrecision );

	TArray< FClothClusterStats > ClusterStats;
	ClusterStats.SetNum( Clusters.Num() );

	ParallelFor( TEXT("NaniteEncode.BuildClothData.PF"), Clusters.Num(), 16,
		[&]( int32 ClusterIndex )
		{
			FCluster& Cluster = Clusters[ ClusterIndex ];
			Cluster.ClothData.Reset();

			if( Cluster.NumTris == 0 || !Cluster.Verts.Format.bHasClothTriangle )
			{
				return;
			}

			BuildClusterClothData( Cluster, Sim, PositionStep, ClusterStats[ ClusterIndex ] );
		} );

	FClothClusterStats Total;
	uint32 NumMixedClusters = 0;
	for( int32 ClusterIndex = 0; ClusterIndex < Clusters.Num(); ClusterIndex++ )
	{
		const FClothClusterStats& Stats = ClusterStats[ ClusterIndex ];
		Total.NumClusters		+= Stats.NumClusters;
		Total.NumVerts			+= Stats.NumVerts;
		Total.NumClothVerts		+= Stats.NumClothVerts;
		Total.NumDwords			+= Stats.NumDwords;
		Total.NumPaletteTris	+= Stats.NumPaletteTris;
		Total.NumOverTolerance	+= Stats.NumOverTolerance;
		Total.MaxError			= FMath::Max( Total.MaxError, Stats.MaxError );
		Total.SumError			+= Stats.SumError;
		Total.SumVertexBits		+= Stats.SumVertexBits;
		Total.NumWalked			+= Stats.NumWalked;
		Total.MaxWalkSteps		= FMath::Max( Total.MaxWalkSteps, Stats.MaxWalkSteps );
		NumMixedClusters		+= Stats.NumClothVerts < Stats.NumVerts ? 1 : 0;
	}

	UE_LOGF( LogStaticMesh, Display,
		"Nanite cloth: '%ls' %u cloth clusters (%u mixed), %u cluster verts (%u cloth), %.1f KB (%.1f bits/vertex, %.1f palette tris/cluster), "
		"rest error avg %.4f max %.4f (position step %.4f), %u clusters over tolerance, %u cloth verts moved off their source vertex's sim triangle (walks of at most %u steps)",
		*DebugName, Total.NumClusters, NumMixedClusters, Total.NumVerts, Total.NumClothVerts, double( Total.NumDwords ) * 4.0 / 1024.0,
		Total.NumVerts ? double( Total.SumVertexBits ) / Total.NumVerts : 0.0,
		Total.NumClusters ? double( Total.NumPaletteTris ) / Total.NumClusters : 0.0,
		Total.NumClothVerts ? Total.SumError / Total.NumClothVerts : 0.0, Total.MaxError, PositionStep, Total.NumOverTolerance,
		Total.NumWalked, Total.MaxWalkSteps );

	// Worst clusters (-LogCmds="LogStaticMesh Verbose")
	TArray< int32 > Order;
	for( int32 ClusterIndex = 0; ClusterIndex < Clusters.Num(); ClusterIndex++ )
	{
		if( ClusterStats[ ClusterIndex ].NumClusters )
			Order.Add( ClusterIndex );
	}
	Order.Sort( [&]( int32 A, int32 B ) { return ClusterStats[A].MaxError / ClusterStats[A].Tolerance > ClusterStats[B].MaxError / ClusterStats[B].Tolerance; } );
	for( int32 i = 0; i < FMath::Min( Order.Num(), 12 ); i++ )
	{
		const FClothClusterStats& S = ClusterStats[ Order[i] ];
		UE_LOGF( LogStaticMesh, Verbose,
			"Nanite cloth:   cluster %d mip %d verts %u (%u cloth) palette %u: max error %.4f (tolerance %.4f, solve %.4f, sim distance %.4f), bary [%.3f, %.3f], offset [%.4f, %.4f], bits %u/%u/%u",
			Order[i], S.MipLevel, S.NumVerts, S.NumClothVerts, S.NumPaletteTris, S.MaxError, S.Tolerance, S.MaxSolveError, S.MaxSimDistance,
			S.BaryRange[0], S.BaryRange[1], S.OffsetRange[0], S.OffsetRange[1], S.Bits[0], S.Bits[1], S.Bits[2] );
	}
}

} // namespace Nanite
