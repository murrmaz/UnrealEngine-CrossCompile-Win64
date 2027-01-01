// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_LOW_LEVEL_TESTS

#include "CoreTypes.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "Math/UnrealMathUtility.h"
#include "Rendering/MorphTargetData.h"
#include "Rendering/MorphTargetVertexCodec.h"
#include "Rendering/MorphTargetVertexInfoBuffers.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "TestHarness.h"

namespace UE::RenderAssets::Tests
{

// A tolerance that quantizes positions to about one unit, so the whole numbers below survive the packing
static constexpr float WholeUnitTolerance = 5000.0f;

/** The first known shader platform that has, or doesn't have, the GPU morph shaders. Which ones are known depends on the target. */
static EShaderPlatform FindShaderPlatform(bool bHasGPUMorphs)
{
	for (int32 Index = 0; Index < SP_NumPlatforms; ++Index)
	{
		const EShaderPlatform Platform = static_cast<EShaderPlatform>(Index);
		if (FDataDrivenShaderPlatformInfo::IsValid(Platform) && FMorphTargetVertexInfoBuffers::IsPlatformShaderSupported(Platform) == bHasGPUMorphs)
		{
			return Platform;
		}
	}
	return SP_NumPlatforms;
}

static bool IsSameDelta(const FMorphTargetDelta& A, const FMorphTargetDelta& B)
{
	return A.SourceIdx == B.SourceIdx
		&& A.PositionDelta.Equals(B.PositionDelta, 0.001f)
		&& A.TangentZDelta.Equals(B.TangentZDelta, 0.001f);
}

static TArray<FMorphTargetDelta> ReadDeltas(const FMorphTargetVertexInfoBuffers& Buffers, uint32 MorphIndex)
{
	TArray<FMorphTargetDelta> Deltas;
	for (FMorphTargetDeltaIterator It(Buffers, MorphIndex); !It.AtEnd(); ++It)
	{
		Deltas.Add(*It);
	}
	return Deltas;
}

static UE::MorphTargetVertexCodec::FDeltaBatchHeader ReadFirstHeader(const FMorphTargetVertexInfoBuffers& Buffers, uint32 MorphIndex)
{
	using namespace UE::MorphTargetVertexCodec;
	FDeltaBatchHeader Header;
	ReadHeader(Header, Buffers.GetDataView().Slice(Buffers.GetBatchStartOffset(MorphIndex) * NumBatchHeaderDwords, NumBatchHeaderDwords));
	return Header;
}

TEST_CASE("RenderAssets::MorphTargetBuffers::Codec returns the deltas it packed", "[RenderAssets][MorphTargetBuffers]")
{
	using namespace UE::MorphTargetVertexCodec;

	constexpr float PositionPrecision = 0.25f;
	constexpr float TangentZPrecision = 1.0f / 2048.0f;

	// Fewer deltas than a batch holds, exactly one batch, and a short batch after full ones
	for (const int32 NumDeltas : { 0, 1, 63, 64, 65, 150 })
	{
		CAPTURE(NumDeltas);
		TArray<FMorphTargetDelta> Source;
		for (int32 Index = 0; Index < NumDeltas; ++Index)
		{
			FMorphTargetDelta& Delta = Source.AddDefaulted_GetRef();
			Delta.SourceIdx = Index * 3 + (Index % 2);
			Delta.PositionDelta = FVector3f(1.0f + Index * 0.25f, -0.5f * Index, (Index % 5) * 100.0f);
			Delta.TangentZDelta = FVector3f((Index % 3) * 0.5f, -0.25f, 0.0f);
		}

		// The codec sorts by vertex
		TArray<FMorphTargetDelta> Reversed;
		for (int32 Index = NumDeltas - 1; Index >= 0; --Index)
		{
			Reversed.Add(Source[Index]);
		}

		TArray<FDeltaBatchHeader> Headers;
		TArray<uint32> Payload;
		Encode(Reversed, nullptr, PositionPrecision, TangentZPrecision, Headers, Payload);
		CHECK(Headers.Num() == (NumDeltas + 63) / 64);

		TArray<FMorphTargetDelta> Decoded;
		Decode(Headers, Payload, PositionPrecision, TangentZPrecision, Decoded);
		REQUIRE(Decoded.Num() == NumDeltas);

		for (int32 Index = 0; Index < NumDeltas; ++Index)
		{
			CAPTURE(Index);
			CHECK(IsSameDelta(Decoded[Index], Source[Index]));
		}
	}
}

TEST_CASE("RenderAssets::MorphTargetBuffers::Vertex ranges decide which tangents are kept", "[RenderAssets][MorphTargetBuffers]")
{
	// Vertices 0-3 need their tangents, and the GPU recomputes the ones of vertices 4-7. Vertex 8 is in no range.
	const FMorphTargetVertexRange Ranges[] = {
		{ .FirstVertex = 0, .NumVertices = 4, .bNeedsTangents = true, .bCanSkipTangentsOnGPU = false },
		{ .FirstVertex = 4, .NumVertices = 4, .bNeedsTangents = false, .bCanSkipTangentsOnGPU = true } };
	constexpr int32 NumVertices = 9;

	const EShaderPlatform GPUMorphPlatform = FindShaderPlatform(true);
	const EShaderPlatform CPUMorphPlatform = FindShaderPlatform(false);
	if (GPUMorphPlatform == SP_NumPlatforms || CPUMorphPlatform == SP_NumPlatforms)
	{
		SKIP("This target doesn't know a shader platform of each kind");
	}

	const FVector3f Tangent(0.5f, -0.25f, 0.0f);

	FMorphTargetLODModel Mixed;
	Mixed.Vertices = {
		{ FVector3f(1.0f, 0.0f, 0.0f), Tangent, 1 },
		{ FVector3f(2.0f, 0.0f, 0.0f), Tangent, 5 },
		{ FVector3f(3.0f, 0.0f, 0.0f), Tangent, 8 } };
	FMorphTargetLODModel Empty;
	FMorphTargetLODModel Recomputed;
	Recomputed.Vertices = {
		{ FVector3f(4.0f, 0.0f, 0.0f), Tangent, 4 },
		{ FVector3f::ZeroVector, Tangent, 6 } };
	const FMorphTargetLODModel* Morphs[] = { &Mixed, &Empty, &Recomputed };

	SECTION("A platform with GPU morphs drops the tangents outside the ranges that need them")
	{
		FMorphTargetVertexInfoBuffers Buffers;
		Buffers.InitMorphResourcesStreaming(GPUMorphPlatform, Ranges, Morphs, NumVertices, WholeUnitTolerance);
		REQUIRE(Buffers.IsMorphResourcesInitialized());
		REQUIRE(Buffers.GetNumMorphs() == 3);
		CHECK(Buffers.GetNumBatches() == 2);
		CHECK(!Buffers.HasEncodedTangentsForAllVertices());
		CHECK(!Buffers.HasCookedCPUMorphTangentsForShaderPlatform(GPUMorphPlatform));

		const TArray<FMorphTargetDelta> MixedDeltas = ReadDeltas(Buffers, 0);
		REQUIRE(MixedDeltas.Num() == 3);
		CHECK(IsSameDelta(MixedDeltas[0], Mixed.Vertices[0]));
		CHECK(IsSameDelta(MixedDeltas[1], { Mixed.Vertices[1].PositionDelta, FVector3f::ZeroVector, 5 }));
		CHECK(IsSameDelta(MixedDeltas[2], { Mixed.Vertices[2].PositionDelta, FVector3f::ZeroVector, 8 }));
		CHECK(Buffers.GetMinimumMorphScale(0) == FVector4f(1.0f, 0.0f, 0.0f, -0.25f));
		CHECK(Buffers.GetMaximumMorphScale(0) == FVector4f(3.0f, 0.0f, 0.0f, 0.5f));

		CHECK(Buffers.GetNumBatches(1) == 0);
		CHECK(ReadDeltas(Buffers, 1).IsEmpty());
		CHECK(Buffers.GetMinimumMorphScale(1) == FVector4f(0.0f, 0.0f, 0.0f, 0.0f));

		// The delta that only moved a tangent is gone
		const TArray<FMorphTargetDelta> RecomputedDeltas = ReadDeltas(Buffers, 2);
		REQUIRE(RecomputedDeltas.Num() == 1);
		CHECK(IsSameDelta(RecomputedDeltas[0], { Recomputed.Vertices[0].PositionDelta, FVector3f::ZeroVector, 4 }));
		CHECK(!ReadFirstHeader(Buffers, 2).bTangents);
	}

	SECTION("All tangents on request, with the batches marked that the GPU may skip")
	{
		FMorphTargetVertexInfoBuffers Buffers;
		Buffers.InitMorphResourcesStreaming(GPUMorphPlatform, Ranges, Morphs, NumVertices, WholeUnitTolerance, true);
		CHECK(Buffers.HasCookedCPUMorphTangentsForShaderPlatform(GPUMorphPlatform));
		CHECK(!Buffers.HasCookedCPUMorphTangentsForShaderPlatform(CPUMorphPlatform));

		const TArray<FMorphTargetDelta> MixedDeltas = ReadDeltas(Buffers, 0);
		REQUIRE(MixedDeltas.Num() == 3);
		CHECK(IsSameDelta(MixedDeltas[1], Mixed.Vertices[1]));
		CHECK(IsSameDelta(MixedDeltas[2], Mixed.Vertices[2]));
		CHECK(ReadDeltas(Buffers, 2).Num() == 2);

		CHECK(ReadFirstHeader(Buffers, 0).bTangents);
		CHECK(!ReadFirstHeader(Buffers, 0).bCanSkipTangentsOnGPU);
		CHECK(ReadFirstHeader(Buffers, 2).bTangents);
		CHECK(ReadFirstHeader(Buffers, 2).bCanSkipTangentsOnGPU);
	}

	SECTION("A platform without GPU morphs keeps all tangents, and only builds data that stays on the CPU")
	{
		FMorphTargetVertexInfoBuffers Buffers;
		Buffers.InitMorphResourcesStreaming(CPUMorphPlatform, Ranges, Morphs, NumVertices, WholeUnitTolerance);
		CHECK(!Buffers.IsMorphResourcesInitialized());
		CHECK(ReadDeltas(Buffers, 0).IsEmpty());

		Buffers.SetEmptyMorphCPUDataOnInitRHI(false);
		Buffers.InitMorphResourcesStreaming(CPUMorphPlatform, Ranges, Morphs, NumVertices, WholeUnitTolerance);
		CHECK(Buffers.IsMorphResourcesInitialized());
		CHECK(Buffers.HasCookedCPUMorphTangentsForShaderPlatform(CPUMorphPlatform));
		CHECK(!Buffers.HasCookedCPUMorphTangentsForShaderPlatform(GPUMorphPlatform));

		const TArray<FMorphTargetDelta> MixedDeltas = ReadDeltas(Buffers, 0);
		REQUIRE(MixedDeltas.Num() == 3);
		CHECK(IsSameDelta(MixedDeltas[1], Mixed.Vertices[1]));
		CHECK(!ReadFirstHeader(Buffers, 2).bCanSkipTangentsOnGPU);
	}
}

TEST_CASE("RenderAssets::MorphTargetBuffers::Packed data written by the caller reads back", "[RenderAssets][MorphTargetBuffers]")
{
	using namespace UE::MorphTargetVertexCodec;

	constexpr float PositionPrecision = 0.25f;
	constexpr float TangentZPrecision = 1.0f / 2048.0f;

	for (const bool bHasGPUMorphs : { true, false })
	{
		const EShaderPlatform ShaderPlatform = FindShaderPlatform(bHasGPUMorphs);
		if (ShaderPlatform == SP_NumPlatforms)
		{
			continue;
		}
		CAPTURE(bHasGPUMorphs);

		// A morph with a full and a short batch, one without deltas, and one with a single delta
		TArray<FMorphTargetDelta> Long;
		for (int32 Index = 0; Index < 70; ++Index)
		{
			Long.Add({ FVector3f(Index * 0.25f, -1.0f, 2.0f), FVector3f(0.5f, 0.0f, -0.25f), static_cast<uint32>(Index * 2) });
		}
		const TArray<FMorphTargetDelta> Short = { { FVector3f(0.0f, 3.0f, 0.0f), FVector3f::ZeroVector, 4 } };

		TArray<FDeltaBatchHeader> Headers;
		TArray<uint32> Payload;
		Encode(Long, nullptr, PositionPrecision, TangentZPrecision, Headers, Payload);
		Encode(Short, nullptr, PositionPrecision, TangentZPrecision, Headers, Payload);
		REQUIRE(Headers.Num() == 3);

		const uint32 BatchesPerMorph[] = { 2, 0, 1 };
		const FVector4f Minimum[] = { FVector4f(0.0f, -1.0f, 2.0f, -0.25f), FVector4f(0.0f, 0.0f, 0.0f, 0.0f), FVector4f(0.0f, 3.0f, 0.0f, 0.0f) };
		const FVector4f Maximum[] = { FVector4f(17.25f, -1.0f, 2.0f, 0.5f), FVector4f(0.0f, 0.0f, 0.0f, 0.0f), FVector4f(0.0f, 3.0f, 0.0f, 0.0f) };

		FMorphTargetVertexInfoBuffers Buffers;
		const TArrayView<uint32> Data = Buffers.AllocatePackedMorphData(ShaderPlatform, BatchesPerMorph, Minimum, Maximum, Payload.Num(), PositionPrecision, TangentZPrecision);
		const int32 HeaderDwords = Headers.Num() * NumBatchHeaderDwords;
		REQUIRE(Data.Num() == HeaderDwords + Payload.Num());
		for (int32 Index = 0; Index < Headers.Num(); ++Index)
		{
			Headers[Index].DataOffset += HeaderDwords * sizeof(uint32);
			WriteHeader(Headers[Index], Data.Slice(Index * NumBatchHeaderDwords, NumBatchHeaderDwords));
		}
		FMemory::Memcpy(&Data[HeaderDwords], Payload.GetData(), Payload.NumBytes());

		CHECK(Buffers.IsMorphResourcesInitialized());
		CHECK(Buffers.GetDataView().Num() == Data.Num() + 3);
		CHECK(Buffers.GetNumMorphs() == 3);
		CHECK(Buffers.GetNumBatches() == 3);
		CHECK(Buffers.GetBatchStartOffset(2) == 2);
		CHECK(Buffers.GetMaximumMorphScale(0) == Maximum[0]);
		CHECK(Buffers.GetMinimumMorphScale(2) == Minimum[2]);
		CHECK(Buffers.HasEncodedTangentsForAllVertices() == !bHasGPUMorphs);
		// Without GPU morphs the CPU is the only reader, so it must keep the data
		CHECK(Buffers.GetEmptyMorphCPUDataOnInitRHI() == bHasGPUMorphs);

		const TArray<FMorphTargetDelta> LongDeltas = ReadDeltas(Buffers, 0);
		REQUIRE(LongDeltas.Num() == Long.Num());
		for (int32 Index = 0; Index < Long.Num(); ++Index)
		{
			CAPTURE(Index);
			CHECK(IsSameDelta(LongDeltas[Index], Long[Index]));
		}
		CHECK(ReadDeltas(Buffers, 1).IsEmpty());
		const TArray<FMorphTargetDelta> ShortDeltas = ReadDeltas(Buffers, 2);
		REQUIRE(ShortDeltas.Num() == 1);
		CHECK(IsSameDelta(ShortDeltas[0], Short[0]));
	}
}

// The bytes below are part of cooked skeletal mesh and morph target data, so the tests pin them.

TEST_CASE("RenderAssets::MorphTargetBuffers::Buffers serialize to the cooked layout", "[RenderAssets][MorphTargetBuffers]")
{
	const EShaderPlatform GPUMorphPlatform = FindShaderPlatform(true);
	if (GPUMorphPlatform == SP_NumPlatforms)
	{
		SKIP("This target doesn't know a shader platform with GPU morphs");
	}

	const FMorphTargetVertexRange Ranges[] = { { .FirstVertex = 0, .NumVertices = 9 } };
	FMorphTargetLODModel Morph;
	Morph.Vertices = {
		{ FVector3f(2.0f, -4.0f, 6.0f), FVector3f(0.5f, 0.0f, 0.0f), 5 },
		{ FVector3f(3.0f, -4.0f, 6.0f), FVector3f(0.5f, 0.0f, 0.0f), 8 } };
	const FMorphTargetLODModel* Morphs[] = { &Morph };

	FMorphTargetVertexInfoBuffers Buffers;
	Buffers.InitMorphResourcesStreaming(GPUMorphPlatform, Ranges, Morphs, 9, WholeUnitTolerance);

	TArray<uint8> Bytes;
	FMemoryWriter Writer(Bytes);
	Writer << Buffers;

	const float PositionPrecision = WholeUnitTolerance * 2.0f * 1e-6f * 100.0f;
	const TArray<uint32> Expected = {
		14,
		// Batch header: data offset in bytes; index bits 2, position bits 1/0/0, has tangents, 2 elements; first index;
		// position minimum; tangent bits and the GPU skip flag; tangent minimum
		40,
		2u | (1u << 5) | (1u << 20) | (2u << 21),
		5,
		2, static_cast<uint32>(-4), 6,
		0,
		1024, 0, 0,
		// Each element's index above the first one, less its place in the batch, then its position above the minimum
		(2u << 3) | (1u << 5),
		// Padding, so that a shader can load four values at the last one
		0, 0, 0,
		// Minimum and maximum of each morph: position, and tangent in w
		1, FMath::AsUInt(2.0f), FMath::AsUInt(-4.0f), FMath::AsUInt(6.0f), FMath::AsUInt(0.0f),
		1, FMath::AsUInt(3.0f), FMath::AsUInt(-4.0f), FMath::AsUInt(6.0f), FMath::AsUInt(0.5f),
		// First batch and batch count of each morph, and the total
		1, 0,
		1, 1,
		1,
		FMath::AsUInt(PositionPrecision), FMath::AsUInt(1.0f / 2048.0f) };
	REQUIRE(Bytes.Num() == Expected.Num() * static_cast<int32>(sizeof(uint32)));
	for (int32 Index = 0; Index < Expected.Num(); ++Index)
	{
		CAPTURE(Index);
		uint32 Value = 0;
		FMemory::Memcpy(&Value, &Bytes[Index * sizeof(uint32)], sizeof(uint32));
		CHECK(Value == Expected[Index]);
	}

	FMorphTargetVertexInfoBuffers Loaded;
	FMemoryReader Reader(Bytes);
	Reader << Loaded;
	CHECK(!Reader.IsError());
	CHECK(Reader.Tell() == Bytes.Num());
	CHECK(Loaded.IsMorphResourcesInitialized());
	const TArray<FMorphTargetDelta> Deltas = ReadDeltas(Loaded, 0);
	REQUIRE(Deltas.Num() == 2);
	CHECK(IsSameDelta(Deltas[0], Morph.Vertices[0]));
	CHECK(IsSameDelta(Deltas[1], Morph.Vertices[1]));
}

TEST_CASE("RenderAssets::MorphTargetBuffers::Morph target LOD serializes to the asset layout", "[RenderAssets][MorphTargetBuffers]")
{
	SECTION("With its deltas")
	{
		FMorphTargetLODModel Model;
		Model.Vertices = { { FVector3f(1.0f, -2.0f, 0.5f), FVector3f(0.0f, 0.5f, 0.0f), 7 } };
		Model.NumBaseMeshVerts = 9;
		Model.SectionIndices = { 2 };
		Model.SourceFilename = TEXT("A");

		TArray<uint8> Bytes;
		FMemoryWriter Writer(Bytes, true);
		Writer << Model;

		const TArray<uint8> Expected = {
			0, 0, 0, 0,
			1, 0, 0, 0,
			0, 0, 128, 63, 0, 0, 0, 192, 0, 0, 0, 63,
			0, 0, 0, 0, 0, 0, 0, 63, 0, 0, 0, 0,
			7, 0, 0, 0,
			9, 0, 0, 0,
			1, 0, 0, 0,
			2, 0, 0, 0,
			0, 0, 0, 0,
			2, 0, 0, 0, 'A', 0 };
		REQUIRE(Bytes == Expected);

		FMorphTargetLODModel Loaded;
		FMemoryReader Reader(Bytes, true);
		Reader << Loaded;
		CHECK(Reader.Tell() == Bytes.Num());
		REQUIRE(Loaded.Vertices.Num() == 1);
		CHECK(IsSameDelta(Loaded.Vertices[0], Model.Vertices[0]));
		CHECK(Loaded.NumVertices == 1);
		CHECK(Loaded.NumBaseMeshVerts == 9);
		CHECK(Loaded.SectionIndices == Model.SectionIndices);
		CHECK(!Loaded.bGeneratedByEngine);
		CHECK(Loaded.SourceFilename == TEXT("A"));
	}

	SECTION("Cooked, with only the number of deltas")
	{
		const TArray<uint8> Bytes = {
			1, 0, 0, 0,
			5, 0, 0, 0,
			9, 0, 0, 0,
			1, 0, 0, 0,
			2, 0, 0, 0,
			1, 0, 0, 0,
			0, 0, 0, 0 };

		FMorphTargetLODModel Loaded;
		FMemoryReader Reader(Bytes, true);
		Reader << Loaded;
		CHECK(!Reader.IsError());
		CHECK(Reader.Tell() == Bytes.Num());
		CHECK(Loaded.Vertices.IsEmpty());
		CHECK(Loaded.NumVertices == 5);
		CHECK(Loaded.NumBaseMeshVerts == 9);
		CHECK(Loaded.SectionIndices == TArray<int32>{ 2 });
		CHECK(Loaded.bGeneratedByEngine);
	}

	SECTION("A file name with the prefix marks a morph target the engine generated")
	{
		FMorphTargetLODModel Model;
		Model.SourceFilename = FString(FMorphTargetLODModel::GeneratedByEnginePrefix) + TEXT("Body");

		TArray<uint8> Bytes;
		FMemoryWriter Writer(Bytes, true);
		Writer << Model;

		FMorphTargetLODModel Loaded;
		FMemoryReader Reader(Bytes, true);
		Reader << Loaded;
		CHECK(Loaded.bGeneratedByEngine);
		CHECK(Loaded.SourceFilename.IsEmpty());
	}
}

} // namespace UE::RenderAssets::Tests

#endif // WITH_LOW_LEVEL_TESTS
