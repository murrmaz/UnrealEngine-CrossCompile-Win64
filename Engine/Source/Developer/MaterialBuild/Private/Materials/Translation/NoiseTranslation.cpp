// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/Translation/NoiseTranslation.h"

#if WITH_EDITOR

#include "Materials/MaterialExpressionNoise.h"
#include "Materials/MaterialExpressionVectorNoise.h"
#include "MIR/MIRExtern.h"

MIR::FValueRef MaterialTranslation::EmitNoise(FMaterialEmitter& Em, MIR::FValueRef WorldPosition, MIR::FValueRef FilterWidth, const MaterialTranslation::FNoiseParams& Params)
{
	const bool bTextureNoise = Params.Function == NOISEFUNCTION_SimplexTex || Params.Function == NOISEFUNCTION_GradientTex || Params.Function == NOISEFUNCTION_GradientTex3D;
	return Em.Extern<MIR::FExternSimpleHLSL>(
		{ MIR::EExternSimpleType::Float1, TEXT("MaterialExpressionNoise($0,$1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11)"), bTextureNoise ? 1 : 0 },
		WorldPosition,
		Em.ConstantFloat(Params.Scale),
		Em.ConstantInt(Params.Quality),
		Em.ConstantInt(Params.Function),
		Em.ConstantBool(Params.bTurbulence),
		Em.ConstantInt(FMath::Clamp(Params.Levels, 1, 10)), // Limits the cost of values out of a reasonable range.
		Em.ConstantFloat(Params.OutputMin),
		Em.ConstantFloat(Params.OutputMax),
		Em.ConstantFloat(Params.LevelScale),
		Em.CastToFloat(FilterWidth ? FilterWidth : Em.ConstantFloat(0.0f), 1),
		Em.ConstantBool(Params.bTiling),
		Em.ConstantFloat(Params.RepeatSize));
}

// Constructs the options of a noise left unassigned with the defaults of FNoiseParams.
static MIR::FValueRef ConstructNoiseOption(MIR::FEmitter& Em, const MIR::FAggregate& Aggregate, int32 AttributeIndex)
{
	const MaterialTranslation::FNoiseParams Defaults;
	switch (AttributeIndex)
	{
		case 0: return Em.ConstantInt(static_cast<int32>(Defaults.Function));
		case 1: return Em.ConstantInt(Defaults.Quality);
		case 2: return Em.ConstantInt(Defaults.Levels);
		case 3: return Em.ConstantFloat(Defaults.LevelScale);
		case 4: return Em.ConstantBool(Defaults.bTurbulence);
		case 5: return Em.ConstantFloat(Defaults.Scale);
		case 6: return Em.ConstantFloat(Defaults.OutputMin);
		case 7: return Em.ConstantFloat(Defaults.OutputMax);
		case 8: return Em.ConstantBool(Defaults.bTiling);
		case 9: return Em.ConstantFloat(Defaults.RepeatSize);
		default: return {};
	}
}

const MIR::FAggregate* MaterialTranslation::GetNoiseOptionsAggregate()
{
	static MIR::FAggregateAttribute Attributes[] =
	{
		{ .Name = TEXT("Function"), .Type = MIR::FType::MakeIntScalar() },
		{ .Name = TEXT("Quality"), .Type = MIR::FType::MakeIntScalar() },
		{ .Name = TEXT("Levels"), .Type = MIR::FType::MakeIntScalar() },
		{ .Name = TEXT("LevelScale"), .Type = MIR::FType::MakeFloatScalar() },
		{ .Name = TEXT("Turbulence"), .Type = MIR::FType::MakeBoolScalar() },
		{ .Name = TEXT("Scale"), .Type = MIR::FType::MakeFloatScalar() },
		{ .Name = TEXT("OutputMin"), .Type = MIR::FType::MakeFloatScalar() },
		{ .Name = TEXT("OutputMax"), .Type = MIR::FType::MakeFloatScalar() },
		{ .Name = TEXT("Tiling"), .Type = MIR::FType::MakeBoolScalar() },
		{ .Name = TEXT("RepeatSize"), .Type = MIR::FType::MakeFloatScalar() },
	};
	static const MIR::FAggregate Aggregate = MIR::FAggregate::Declare(TEXT("FNoiseOptions"), Attributes, ConstructNoiseOption);
	return &Aggregate;
}

MIR::FValueRef MaterialTranslation::EmitNoise(FMaterialEmitter& Em, MIR::FValueRef WorldPosition, MIR::FValueRef FilterWidth, MIR::FValueRef Options)
{
	if (!Options)
	{
		return EmitNoise(Em, WorldPosition, FilterWidth, MaterialTranslation::FNoiseParams{});
	}
	if (Options.IsPoison())
	{
		return Options;
	}
	if (Options->Type.AsAggregate() != GetNoiseOptionsAggregate())
	{
		return Em.Error(TEXT("The options of a noise are an FNoiseOptions."));
	}

	// An option carrying an error reports it rather than a generic one.
	MIR::FValueRef Values[10];
	for (int32 Index = 0; Index < UE_ARRAY_COUNT(Values); ++Index)
	{
		Values[Index] = Em.Subscript(Options, Index);
	}
	if (MIR::FValueRef ErrorValue = Em.Check(TConstArrayView<MIR::FValueRef>(Values)))
	{
		return ErrorValue;
	}

	const TOptional<MIR::TInteger> Function = Values[0]->TryGetConstantInteger();
	const TOptional<MIR::TInteger> Quality = Values[1]->TryGetConstantInteger();
	const TOptional<MIR::TInteger> Levels = Values[2]->TryGetConstantInteger();
	const TOptional<MIR::TFloat> LevelScale = Values[3]->TryGetConstantFloat();
	const TOptional<bool> bTurbulence = Values[4]->TryGetConstantBool();
	const TOptional<MIR::TFloat> Scale = Values[5]->TryGetConstantFloat();
	const TOptional<MIR::TFloat> OutputMin = Values[6]->TryGetConstantFloat();
	const TOptional<MIR::TFloat> OutputMax = Values[7]->TryGetConstantFloat();
	const TOptional<bool> bTiling = Values[8]->TryGetConstantBool();
	const TOptional<MIR::TFloat> RepeatSize = Values[9]->TryGetConstantFloat();
	if (!Function || !Quality || !Levels || !LevelScale || !bTurbulence || !Scale || !OutputMin || !OutputMax || !bTiling || !RepeatSize)
	{
		return Em.Error(TEXT("The options of a noise must be constant."));
	}

	MaterialTranslation::FNoiseParams Params;
	Params.Function = static_cast<ENoiseFunction>(*Function);
	Params.Quality = static_cast<int32>(*Quality);
	Params.Levels = static_cast<int32>(*Levels);
	Params.LevelScale = *LevelScale;
	Params.bTurbulence = *bTurbulence;
	Params.Scale = *Scale;
	Params.OutputMin = *OutputMin;
	Params.OutputMax = *OutputMax;
	Params.bTiling = *bTiling;
	Params.RepeatSize = *RepeatSize;
	return EmitNoise(Em, WorldPosition, FilterWidth, Params);
}

MIR::FValueRef MaterialTranslation::EmitVectorNoise(FMaterialEmitter& Em, MIR::FValueRef Position, EVectorNoiseFunction Function, int32 Quality, bool bTiling, float TileSize)
{
	// LWC_TODO - maybe possible/useful to add LWC-aware noise functions
	const MIR::FValueRef Noise = Em.Extern<MIR::FExternSimpleHLSL>(
		{ MIR::EExternSimpleType::Float4, TEXT("MaterialExpressionVectorNoise($0,$1,$2,$3,$4)") },
		Em.Cast(Position, MIR::FType::MakeFloatVector(3)),
		Em.ConstantInt(Quality),
		Em.ConstantInt(Function),
		Em.ConstantBool(bTiling),
		Em.ConstantFloat(TileSize));

	// Only some noise functions fill in all four components.
	return Function == VNF_GradientALU || Function == VNF_VoronoiALU ? Noise : Em.Cast(Noise, MIR::FType::MakeFloatVector(3));
}

MIR::FValueRef MaterialTranslation::EmitSobol(FMaterialEmitter& Em, MIR::FValueRef Cell, MIR::FValueRef Index, MIR::FValueRef Seed)
{
	// floor(Cell) + float2(SobolIndex(SobolPixel(Cell), Index) ^ (Seed * 0x10000) & 0xffff) / float(0x10000)
	Cell = Em.CastToFloat(Cell, 2);
	const MIR::FValueRef Bits = Em.Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Int2, TEXT("SobolIndex(SobolPixel(uint2($0)), uint($1))"), /*EstimatedTextureSamples=*/2 }, Cell, Index);
	const MIR::FValueRef SeedBits = Em.CastToInt(Em.Multiply(Em.CastToFloat(Seed, 2), Em.ConstantFloat(65536.0f)), 2);
	const MIR::FValueRef Masked = Em.BitwiseAnd(Em.BitwiseXor(Bits, SeedBits), Em.ConstantInt(0xffff));
	return Em.Add(Em.Floor(Cell), Em.Divide(Em.CastToFloat(Masked, 2), Em.ConstantFloat(65536.0f)));
}

MIR::FValueRef MaterialTranslation::EmitTemporalSobol(FMaterialEmitter& Em, MIR::FValueRef Index, MIR::FValueRef Seed)
{
	// float2(SobolIndex(SobolPixel(uint2(SvPosition.xy)), StateFrameIndexMod8 + 8 * Index) ^ (uint2(Seed * 0x10000) & 0xffff)) / 0x10000
	const MIR::FValueRef FrameIndex = Em.Add(Em.StateFrameIndexMod8(), Em.Multiply(Em.CastToInt(Index, 1), Em.ConstantInt(8)));
	const MIR::FValueRef Bits = Em.Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Int2, TEXT("SobolIndex(SobolPixel(uint2(Parameters.SvPosition.xy)), uint($0))"), /*EstimatedTextureSamples=*/2 }, FrameIndex);
	const MIR::FValueRef Scale = Em.ConstantFloat(65536.0f);
	const MIR::FValueRef SeedBits = Em.BitwiseAnd(Em.CastToInt(Em.Multiply(Em.CastToFloat(Seed, 2), Scale), 2), Em.ConstantInt2({ 0xffff, 0xffff }));
	return Em.Divide(Em.CastToFloat(Em.BitwiseXor(Bits, SeedBits), 2), Scale);
}

#endif // WITH_EDITOR
