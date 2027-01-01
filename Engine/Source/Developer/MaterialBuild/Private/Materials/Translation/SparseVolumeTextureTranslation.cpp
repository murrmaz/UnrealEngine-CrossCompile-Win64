// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/Translation/SparseVolumeTextureTranslation.h"

#if WITH_EDITOR

#include "Materials/Translation/MaterialModuleData.h"
#include "Materials/Translation/MaterialUniforms.h"
#include "MIR/MIRExtern.h"
#include "SparseVolumeTexture/SparseVolumeTexture.h"

static void EmitSVTAddressMode(MIR::FExternPrinterHLSL& Printer, TextureAddress Addr)
{
	switch (Addr)
	{
		case TA_Clamp:  Printer << TEXTVIEW("SVTADDRESSMODE_CLAMP");  break;
		case TA_Mirror: Printer << TEXTVIEW("SVTADDRESSMODE_MIRROR"); break;
		case TA_Wrap:   
		default:		Printer << TEXTVIEW("SVTADDRESSMODE_WRAP");   break; // Fall back to Wrap.
	}
}

static void ResolveSVTAddressModes(USparseVolumeTexture const* SVT, ESamplerSourceMode SamplerSourceMode, TextureAddress& OutAddressX, TextureAddress& OutAddressY, TextureAddress& OutAddressZ)
{
	OutAddressX = OutAddressY = OutAddressZ = TA_Wrap;
	if (!SVT)
	{
		return;
	}
	switch (SamplerSourceMode)
	{
		case SSM_FromTextureAsset:
			OutAddressX = SVT->GetTextureAddressX();
			OutAddressY = SVT->GetTextureAddressY();
			OutAddressZ = SVT->GetTextureAddressZ();
			break;
		case SSM_Wrap_WorldGroupSettings:
			OutAddressX = OutAddressY = OutAddressZ = TA_Wrap;
			break;
		case SSM_Clamp_WorldGroupSettings:
		case SSM_TerrainWeightmapGroupSettings:
			OutAddressX = OutAddressY = OutAddressZ = TA_Clamp;
			break;
		default:
			checkNoEntry();
			break;
	}
}

// Declares the two uniforms the renderer packs for a sparse volume texture as read by the extern being analyzed.
static void ReadSVTUniforms(MIR::FExternAnalysisContext& Context, const MIR::FValue* SVTUniform)
{
	MaterialTranslation::ReadPackedUniform(Context, EMaterialUniformSourceKind::SparseVolumeTexture, SVTUniform, 0, 0);
	MaterialTranslation::ReadPackedUniform(Context, EMaterialUniformSourceKind::SparseVolumeTexture, SVTUniform, 0, 1);
}

static void PrintSVTUniforms(MIR::FExternPrinterHLSL& Printer, const MIR::FValue* SVTUniform)
{
	Printer << TEXTVIEW("SparseVolumeTextureUnpackUniforms(")
		<< MaterialTranslation::GetPackedUniform(Printer, EMaterialUniformSourceKind::SparseVolumeTexture, SVTUniform, 0, 0) << TEXTVIEW(", ")
		<< MaterialTranslation::GetPackedUniform(Printer, EMaterialUniformSourceKind::SparseVolumeTexture, SVTUniform, 0, 1) << TEXT(')');
}

static MIR::FValueRef EmitSparseVolumeTextureRead(FMaterialEmitter& Em, MIR::FValueRef InSVTValue, MIR::FValueRef UVW, MIR::FValueRef MipValue, MIR::FValueRef TexCoordDdx, MIR::FValueRef TexCoordDdy, int32 AttributeSet, MIR::ETextureReadMode Mode, ESamplerSourceMode SamplerSourceMode)
{
	using namespace MIR::PrintTokens;

	struct FSVTMipLevelExtern
	{
		MIR::ETextureReadMode Mode;

		MIR::FExternInfo GetInfo() const
		{
			return {
				.Name  = TEXTVIEW("SVTMipLevel"),
				.Type  = MIR::FType::MakeFloatScalar(),
				.Flags = MIR::EExternFlags::NoDifferentials | MIR::EExternFlags::Pure | (UsesScreenSpaceDerivatives() ? MIR::EExternFlags::UsesScreenSpaceDerivatives : MIR::EExternFlags::None),
			};
		}

		// Whether the mip comes from the derivatives of the coordinates across the neighboring pixels.
		bool UsesScreenSpaceDerivatives() const
		{
			return Mode == MIR::ETextureReadMode::MipAuto || Mode == MIR::ETextureReadMode::MipBias;
		}

		void Analyze(MIR::FExternAnalysisContext& Context)
		{
			if (Mode != MIR::ETextureReadMode::MipLevel)
			{
				ReadSVTUniforms(Context, Context.GetArgument(0));
			}
		}

		void ToHLSL(MIR::FExternPrinterHLSL& Printer) const
		{
			if (Mode == MIR::ETextureReadMode::MipLevel)
			{
				Printer << Printer.Arg(0);
				return;
			}

			Printer << TEXTVIEW("SparseVolumeTextureCalculateMipLevel") << BeginArgs;
			Printer << ListSeparator;
			PrintSVTUniforms(Printer, Printer.Arg(0));
			switch (Mode)
			{
				case MIR::ETextureReadMode::MipAuto:
					Printer << ListSeparator << TEXTVIEW("DDX(") << Printer.Arg(1) << TEXTVIEW(")");
					Printer << ListSeparator << TEXTVIEW("DDY(") << Printer.Arg(1) << TEXTVIEW(")");
					Printer << ListSeparator << TEXTVIEW("0.0");
					break;
				case MIR::ETextureReadMode::MipBias:
					Printer << ListSeparator << TEXTVIEW("DDX(") << Printer.Arg(1) << TEXTVIEW(")");
					Printer << ListSeparator << TEXTVIEW("DDY(") << Printer.Arg(1) << TEXTVIEW(")");
					Printer << ListSeparator << Printer.Arg(2);
					break;
				case MIR::ETextureReadMode::Derivatives:
					Printer << ListSeparator << Printer.Arg(1);
					Printer << ListSeparator << Printer.Arg(2);
					Printer << ListSeparator << TEXTVIEW("0.0");
					break;
				default:
					UE_MIR_UNREACHABLE();
			}
			Printer << ListSeparator << TEXTVIEW("Parameters.SvPosition.xy");
			Printer << EndArgs;
		}

		void EmitDebugInfo(FString& Out) const
		{
			Out.Appendf(TEXT("Mode=%d"), (int32)Mode);
		}

		void CopyTo(FSVTMipLevelExtern& Other) const
		{
			Other.Mode = Mode;
		}
	};

	// Voxel-space coords (float3) for a single integer mip level.
	struct FSVTPageTableSampleExtern
	{
		TextureAddress AddressX;
		TextureAddress AddressY;
		TextureAddress AddressZ;
		bool bIsSecondMip;

		MIR::FExternInfo GetInfo() const
		{
			return {
				.Name  = TEXTVIEW("SVTPageTableSample"),
				.Type  = MIR::FType::MakeFloatVector(3),
				.Flags = MIR::EExternFlags::NoDifferentials | MIR::EExternFlags::Pure,
				.EstimatedTextureSamples = 1, // The page table read.
			};
		}

		void Analyze(MIR::FExternAnalysisContext& Context)
		{
			ReadSVTUniforms(Context, Context.GetArgument(0));
		}

		void ToHLSL(MIR::FExternPrinterHLSL& Printer) const
		{
			MIR::FTextureUniformRef const* SVTUniform = Printer.Arg(0)->As<MIR::FTextureUniformRef>();
			check(SVTUniform && SVTUniform->Type.IsSparseVolumeTexture());
			FMaterialUniformTableData const& TableData = MaterialTranslation::GetMaterialUniformTableData(Printer);
			const int32 N = MaterialTranslation::GetTextureRow(*Printer.Module, SVTUniform);

			const FStringView PageTableFn = bIsSecondMip ? TEXTVIEW("SparseVolumeTextureSamplePageTableSecondMipWrapper") : TEXTVIEW("SparseVolumeTextureSamplePageTable");

			Printer << PageTableFn << BeginArgs << ListSeparator << TableData.Resource(EMaterialTableResource::SparseVolumeTexturePageTable, N) << ListSeparator;
			PrintSVTUniforms(Printer, SVTUniform);
			Printer << ListSeparator << Printer.Arg(1);  // TexCoord
			Printer << ListSeparator; EmitSVTAddressMode(Printer, AddressX);
			Printer << ListSeparator; EmitSVTAddressMode(Printer, AddressY);
			Printer << ListSeparator; EmitSVTAddressMode(Printer, AddressZ);
			Printer << ListSeparator << Printer.Arg(2);  // Pre-rounded mip level
			Printer << EndArgs;
		}

		void EmitDebugInfo(FString& Out) const
		{
			Out.Appendf(TEXT("bIsSecondMip=%d, AddressX=%d, AddressY=%d, AddressZ=%d"), bIsSecondMip ? 1 : 0, (int32)AddressX, (int32)AddressY, (int32)AddressZ);
		}

		void CopyTo(FSVTPageTableSampleExtern& Other) const
		{
			Other.AddressX = AddressX;
			Other.AddressY = AddressY;
			Other.AddressZ = AddressZ;
			Other.bIsSecondMip = bIsSecondMip;
		}
	};

	struct FSVTPhysicalSampleExtern
	{
		int32 AttributeSet;
		bool bIsSecondMip;

		MIR::FExternInfo GetInfo() const
		{
			return {
				.Name  = TEXTVIEW("SVTPhysicalSample"),
				.Type  = MIR::FType::MakeFloatVector(4),
				.Flags = MIR::EExternFlags::NoDifferentials | MIR::EExternFlags::Pure,
				.EstimatedTextureSamples = 1, // The physical tile data read.
			};
		}

		void ToHLSL(MIR::FExternPrinterHLSL& Printer) const
		{
			MIR::FTextureUniformRef const* SVTUniform = Printer.Arg(0)->As<MIR::FTextureUniformRef>();
			check(SVTUniform && SVTUniform->Type.IsSparseVolumeTexture());
			FMaterialUniformTableData const& TableData = MaterialTranslation::GetMaterialUniformTableData(Printer);
			const int32 N = MaterialTranslation::GetTextureRow(*Printer.Module, SVTUniform);

			const FStringView Fn = bIsSecondMip ? TEXTVIEW("SparseVolumeTextureSamplePhysicalTileDataSecondMipWrapper") : TEXTVIEW("SparseVolumeTextureSamplePhysicalTileData");

			Printer << Fn << BeginArgs;
			Printer << ListSeparator << TableData.Resource(EMaterialTableResource::SparseVolumeTexturePhysicalA, N);
			Printer << ListSeparator << TableData.Resource(EMaterialTableResource::SparseVolumeTexturePhysicalB, N);
			Printer << ListSeparator << TableData.Resource(EMaterialTableResource::SparseVolumeTexturePhysicalSampler, N);
			Printer << ListSeparator << Printer.Arg(1);  // Page-table coord
			Printer << ListSeparator << AttributeSet;
			Printer << EndArgs;
		}

		void EmitDebugInfo(FString& Out) const
		{
			Out.Appendf(TEXT("AttributeSet=%d, bIsSecondMip=%d"), AttributeSet, bIsSecondMip ? 1 : 0);
		}

		void CopyTo(FSVTPhysicalSampleExtern& Other) const
		{
			Other.AttributeSet = AttributeSet;
			Other.bIsSecondMip = bIsSecondMip;
		}
	};

	struct FSVTCombineMipsExtern
	{
		MIR::FExternInfo GetInfo() const
		{
			return {
				.Name  = TEXTVIEW("SVTCombineMips"),
				.Type  = MIR::FType::MakeFloatVector(4),
				.Flags = MIR::EExternFlags::NoDifferentials | MIR::EExternFlags::Pure,
			};
		}

		void ToHLSL(MIR::FExternPrinterHLSL& Printer) const
		{
			Printer << TEXTVIEW("SparseVolumeTextureCombineMipSamples") << BeginArgs;
			Printer << ListSeparator << Printer.Arg(0);
			Printer << ListSeparator << Printer.Arg(1);
			Printer << ListSeparator << Printer.Arg(2);
			Printer << EndArgs;
		}
	};

	// A shader stage switch can give each stage its own texture. The compute stage reads the texture of the pixel stage, and the
	// vertex stage can't sample.
	const MIR::FValueRef SVTValue = InSVTValue.To(InSVTValue->GetStageValue(MIR::Stage_Pixel));
	if (!SVTValue->As<MIR::FTextureUniformRef>())
	{
		return Em.Error(TEXT("The pixel shader has no sparse volume texture to sample."));
	}

	TextureAddress AddrX = TA_Wrap;
	TextureAddress AddrY = TA_Wrap;
	TextureAddress AddrZ = TA_Wrap;
	if (MIR::FTextureUniformRef const* SVTUniform = SVTValue->As<MIR::FTextureUniformRef>(); SVTUniform && SVTUniform->Type.IsSparseVolumeTexture())
	{
		ResolveSVTAddressModes(Cast<USparseVolumeTexture>(SVTUniform->Texture), SamplerSourceMode, AddrX, AddrY, AddrZ);
	}

	auto BuildOneStage = [&](MIR::ETextureReadMode StageMode, MIR::FValueRef DdxArg, MIR::FValueRef DdyArg) -> MIR::FValueRef
	{
		MIR::FValueRef MipLevel;
		switch (StageMode)
		{
			case MIR::ETextureReadMode::MipLevel:		MipLevel = Em.Extern<FSVTMipLevelExtern>({ StageMode }, MipValue);					break;
			case MIR::ETextureReadMode::MipAuto:		MipLevel = Em.Extern<FSVTMipLevelExtern>({ StageMode }, SVTValue, UVW);				break;
			case MIR::ETextureReadMode::MipBias:		MipLevel = Em.Extern<FSVTMipLevelExtern>({ StageMode }, SVTValue, UVW, MipValue);	break;
			case MIR::ETextureReadMode::Derivatives:	MipLevel = Em.Extern<FSVTMipLevelExtern>({ StageMode }, SVTValue, DdxArg, DdyArg);	break;
			default: UE_MIR_UNREACHABLE();
		}

		const MIR::FValueRef FloorMip = Em.Floor(MipLevel);
		const MIR::FValueRef CeilMip  = Em.Ceil(MipLevel);
		const MIR::FValueRef FracMip  = Em.Frac(MipLevel);

		const MIR::FValueRef PageTableLo = Em.Extern<FSVTPageTableSampleExtern>({ AddrX, AddrY, AddrZ, /*bIsSecondMip=*/false }, SVTValue, UVW, FloorMip);
		const MIR::FValueRef PageTableHi = Em.Extern<FSVTPageTableSampleExtern>({ AddrX, AddrY, AddrZ, /*bIsSecondMip=*/true  }, SVTValue, UVW, CeilMip);

		const MIR::FValueRef SampleLo = Em.Extern<FSVTPhysicalSampleExtern>({ AttributeSet, /*bIsSecondMip=*/false }, SVTValue, PageTableLo);
		const MIR::FValueRef SampleHi = Em.Extern<FSVTPhysicalSampleExtern>({ AttributeSet, /*bIsSecondMip=*/true  }, SVTValue, PageTableHi);

		return Em.Extern<FSVTCombineMipsExtern>({}, SampleLo, SampleHi, FracMip);
	};

	const MIR::FType ResultType = MIR::FType::MakeFloatVector(4);
	const MIR::FValueRef VertexValue = Em.AnalysisError(ResultType, TEXTVIEW("SparseVolumeTextureSample is not supported in the vertex shader"));
	const MIR::FValueRef PixelValue = BuildOneStage(Mode, TexCoordDdx, TexCoordDdy);
	
	MIR::FValueRef ComputeValue = PixelValue;
	if (Mode == MIR::ETextureReadMode::MipAuto || Mode == MIR::ETextureReadMode::MipBias)
	{
		MIR::FValueRef AnalyticalDdx = Em.TryAnalyticalPartialDerivative(UVW, MIR::EDerivativeAxis::X);
		MIR::FValueRef AnalyticalDdy = AnalyticalDdx.IsValid() ? Em.TryAnalyticalPartialDerivative(UVW, MIR::EDerivativeAxis::Y) : MIR::FValueRef{};
		if (AnalyticalDdy.IsValid())
		{
			if (Mode == MIR::ETextureReadMode::MipBias)
			{
				const MIR::FValueRef BiasScale = Em.Exponential2(Em.CastToFloatKind(MipValue));
				AnalyticalDdx = Em.Multiply(AnalyticalDdx, BiasScale);
				AnalyticalDdy = Em.Multiply(AnalyticalDdy, BiasScale);
			}
			ComputeValue = BuildOneStage(MIR::ETextureReadMode::Derivatives, AnalyticalDdx, AnalyticalDdy);
		}
	}

	return Em.StageSwitch(ResultType, VertexValue, PixelValue, ComputeValue);
}

MIR::FValueRef MaterialTranslation::EmitSparseVolumeTextureSample(FMaterialEmitter& Em, MIR::FValueRef Texture, MIR::FValueRef UVW, const FMaterialEmitter::FTextureSampleMip& Mip, int32 AttributeSet, ESamplerSourceMode SamplerSourceMode)
{
	if (!Texture || !UVW)
	{
		return {};
	}
	if (MIR::FValueRef ErrorValue = Em.Check(Texture, UVW))
	{
		return ErrorValue;
	}

	MIR::ETextureReadMode ReadMode;
	switch (Mip.Mode)
	{
		case TMVM_None:       ReadMode = MIR::ETextureReadMode::MipAuto;     break;
		case TMVM_MipBias:    ReadMode = MIR::ETextureReadMode::MipBias;     break;
		case TMVM_MipLevel:   ReadMode = MIR::ETextureReadMode::MipLevel;    break;
		case TMVM_Derivative: ReadMode = MIR::ETextureReadMode::Derivatives; break;
		default: UE_MIR_UNREACHABLE();
	}

	return EmitSparseVolumeTextureRead(Em, Texture, UVW, Mip.Value, Mip.Ddx, Mip.Ddy, AttributeSet, ReadMode, SamplerSourceMode);
}

#endif // WITH_EDITOR
