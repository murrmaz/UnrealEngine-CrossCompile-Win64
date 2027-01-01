// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/UMSLCompilerPrivate.h"

#if WITH_EDITOR
#include "Curves/CurveLinearColorAtlas.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "MaterialCache/MaterialCacheAttribute.h"
#include "MaterialCache/MaterialCacheCodeGen.h"
#include "MaterialCache/MaterialCacheVirtualTextureTag.h"
#include "Materials/MaterialExpressionDBufferTexture.h"
#include "Materials/MaterialExpressionMaterialCache.h"
#include "Materials/MaterialExpressionNoise.h"
#include "Materials/MaterialExpressionPathTracingBufferTexture.h"
#include "Materials/MaterialExpressionSamplePhysicsField.h"
#include "Materials/MaterialExpressionSpeedTree.h"
#include "Materials/MaterialExpressionVectorNoise.h"
#include "Materials/MaterialParameterCollection.h"
#include "Materials/Translation/DistanceFieldTranslation.h"
#include "Materials/Translation/NoiseTranslation.h"
#include "Materials/Translation/PhysicsFieldTranslation.h"
#include "Materials/Translation/MaterialSceneTextureTranslation.h"
#include "Materials/Translation/SparseVolumeTextureTranslation.h"
#include "Materials/Translation/VirtualTextureTranslation.h"
#include "RenderUtils.h"
#include "ShaderPlatformConfig.h"
#include "VT/RuntimeVirtualTexture.h"

namespace UE::UMSL::Private
{

// Whether Type is a texture collection, regular or virtual.
static bool IsTextureCollectionType(MIR::FType Type)
{
	return Type.IsTextureCollection() || MaterialTranslation::IsVirtualTextureCollectionType(Type);
}

// The names of the boolean properties of the shader platforms (see FGenericDataDrivenShaderPlatformInfo), sorted. The
// values of UE::EShaderPlatformInfo index them.
static TConstArrayView<FString> GetShaderPlatformInfoNames()
{
	static const TArray<FString> Names = []()
	{
		TArray<FString> Result;
		FGenericDataDrivenShaderPlatformInfo::PropertyToShaderPlatformFunctionMap.GetKeys(Result);
		Result.Sort();
		return Result;
	}();
	return Names;
}

// The builtin enums, of int type, whose values are those of engine enums, e.g. ESpace, the bases of the Transform and
// Transform Position expressions.
static TConstArrayView<FEnumDesc> GetBuiltinEnums()
{
	static const TArray<FEnumDesc> Enums = []()
	{
		auto Value = [](const TCHAR* Name, int32 InValue) { return FUMSLEnumValue{ Name, static_cast<double>(InValue) }; };
		TArray<FEnumDesc> E;
		E.Add({ TEXT("ESpace"), MIR::EScalarKind::Integer,
		{
			Value(TEXT("Tangent"),             MCB_Tangent),
			Value(TEXT("Local"),               MCB_Local),
			Value(TEXT("World"),               MCB_World),
			Value(TEXT("CameraRelativeWorld"), MCB_TranslatedWorld),
			Value(TEXT("PeriodicWorld"),       MCB_PeriodicWorld),
			Value(TEXT("FirstPerson"),         MCB_FirstPerson),
			Value(TEXT("View"),                MCB_View),
			Value(TEXT("Camera"),              MCB_Camera),
			Value(TEXT("Instance"),            MCB_Instance),
		} });
		E.Add({ TEXT("ESamplerSource"), MIR::EScalarKind::Integer,
		{
			Value(TEXT("FromAsset"),        SSM_FromTextureAsset),
			Value(TEXT("Wrap"),             SSM_Wrap_WorldGroupSettings),
			Value(TEXT("Clamp"),            SSM_Clamp_WorldGroupSettings),
			Value(TEXT("TerrainWeightmap"), SSM_TerrainWeightmapGroupSettings),
		} });
		using EPathTracingRayType = FMaterialEmitter::EPathTracingRayType;
		E.Add({ TEXT("EPathTracingRay"), MIR::EScalarKind::Integer,
		{
			Value(TEXT("Main"),             static_cast<int32>(EPathTracingRayType::Main)),
			Value(TEXT("Shadow"),           static_cast<int32>(EPathTracingRayType::Shadow)),
			Value(TEXT("IndirectDiffuse"),  static_cast<int32>(EPathTracingRayType::IndirectDiffuse)),
			Value(TEXT("IndirectSpecular"), static_cast<int32>(EPathTracingRayType::IndirectSpecular)),
			Value(TEXT("IndirectVolume"),   static_cast<int32>(EPathTracingRayType::IndirectVolume)),
		} });
		E.Add({ TEXT("EFeatureLevel"), MIR::EScalarKind::Integer,
		{
			Value(TEXT("ES3_1"), ERHIFeatureLevel::ES3_1),
			Value(TEXT("SM5"),   ERHIFeatureLevel::SM5),
			Value(TEXT("SM6"),   ERHIFeatureLevel::SM6),
		} });
		E.Add({ TEXT("EShadingPath"), MIR::EScalarKind::Integer,
		{
			Value(TEXT("Deferred"), ERHIShadingPath::Deferred),
			Value(TEXT("Forward"),  ERHIShadingPath::Forward),
			Value(TEXT("Mobile"),   ERHIShadingPath::Mobile),
		} });
		E.Add({ TEXT("EBindlessConfiguration"), MIR::EScalarKind::Integer,
		{
			Value(TEXT("Disabled"),   static_cast<int32>(ERHIBindlessConfiguration::Disabled)),
			Value(TEXT("RayTracing"), static_cast<int32>(ERHIBindlessConfiguration::RayTracing)),
			Value(TEXT("Minimal"),    static_cast<int32>(ERHIBindlessConfiguration::Minimal)),
			Value(TEXT("All"),        static_cast<int32>(ERHIBindlessConfiguration::All)),
		} });
		E.Add({ TEXT("ENoiseFunction"), MIR::EScalarKind::Integer,
		{
			Value(TEXT("Simplex"),        NOISEFUNCTION_SimplexTex),
			Value(TEXT("Gradient"),       NOISEFUNCTION_GradientTex),
			Value(TEXT("FastGradient3D"), NOISEFUNCTION_GradientTex3D),
			Value(TEXT("GradientALU"),    NOISEFUNCTION_GradientALU),
			Value(TEXT("ValueALU"),       NOISEFUNCTION_ValueALU),
			Value(TEXT("Voronoi"),        NOISEFUNCTION_VoronoiALU),
		} });
		E.Add({ TEXT("ESceneTexture"), MIR::EScalarKind::Integer,
		{
			Value(TEXT("SceneColor"),           PPI_SceneColor),
			Value(TEXT("SceneDepth"),           PPI_SceneDepth),
			Value(TEXT("DiffuseColor"),         PPI_DiffuseColor),
			Value(TEXT("SpecularColor"),        PPI_SpecularColor),
			Value(TEXT("SubsurfaceColor"),      PPI_SubsurfaceColor),
			Value(TEXT("BaseColor"),            PPI_BaseColor),
			Value(TEXT("Specular"),             PPI_Specular),
			Value(TEXT("Metallic"),             PPI_Metallic),
			Value(TEXT("WorldNormal"),          PPI_WorldNormal),
			Value(TEXT("SeparateTranslucency"), PPI_SeparateTranslucency),
			Value(TEXT("Opacity"),              PPI_Opacity),
			Value(TEXT("Roughness"),            PPI_Roughness),
			Value(TEXT("MaterialAO"),           PPI_MaterialAO),
			Value(TEXT("CustomDepth"),          PPI_CustomDepth),
			Value(TEXT("PostProcessInput0"),    PPI_PostProcessInput0),
			Value(TEXT("PostProcessInput1"),    PPI_PostProcessInput1),
			Value(TEXT("PostProcessInput2"),    PPI_PostProcessInput2),
			Value(TEXT("PostProcessInput3"),    PPI_PostProcessInput3),
			Value(TEXT("PostProcessInput4"),    PPI_PostProcessInput4),
			Value(TEXT("PostProcessInput5"),    PPI_PostProcessInput5),
			Value(TEXT("PostProcessInput6"),    PPI_PostProcessInput6),
			Value(TEXT("ShadingModelColor"),    PPI_ShadingModelColor),
			Value(TEXT("ShadingModelID"),       PPI_ShadingModelID),
			Value(TEXT("AmbientOcclusion"),     PPI_AmbientOcclusion),
			Value(TEXT("CustomStencil"),        PPI_CustomStencil),
			Value(TEXT("StoredBaseColor"),      PPI_StoredBaseColor),
			Value(TEXT("StoredSpecular"),       PPI_StoredSpecular),
			Value(TEXT("Velocity"),             PPI_Velocity),
			Value(TEXT("WorldTangent"),         PPI_WorldTangent),
			Value(TEXT("Anisotropy"),           PPI_Anisotropy),
			Value(TEXT("IsFirstPerson"),        PPI_IsFirstPerson),
			Value(TEXT("ToonShadingId"),        PPI_ToonShadingId),
		} });
		E.Add({ TEXT("EDBufferTexture"), MIR::EScalarKind::Integer,
		{
			Value(TEXT("A"), DBT_A),
			Value(TEXT("B"), DBT_B),
			Value(TEXT("C"), DBT_C),
		} });
		E.Add({ TEXT("EPathTracingBuffer"), MIR::EScalarKind::Integer,
		{
			Value(TEXT("Radiance"),         PTBT_Radiance),
			Value(TEXT("DenoisedRadiance"), PTBT_DenoisedRadiance),
			Value(TEXT("Albedo"),           PTBT_Albedo),
			Value(TEXT("Normal"),           PTBT_Normal),
			Value(TEXT("Variance"),         PTBT_Variance),
		} });
		decltype(FUMSLEnum::Values) PlatformInfos;
		for (const FString& Name : GetShaderPlatformInfoNames())
		{
			PlatformInfos.Add(Value(*Name.RightChop(Name.Len() > 1 && Name[0] == TEXT('b') && FChar::IsUpper(Name[1]) ? 1 : 0), PlatformInfos.Num()));
		}
		E.Add({ TEXT("EShaderPlatformInfo"), MIR::EScalarKind::Integer, MoveTemp(PlatformInfos) });
		// A physics field target names its type in the high byte of its value, and its index in its type in the low byte.
		auto PhysicsField = [&Value](const TCHAR* Name, EFieldOutputType OutputType, int32 Target) { return Value(Name, (static_cast<int32>(OutputType) << 8) | Target); };
		E.Add({ TEXT("EPhysicsField"), MIR::EScalarKind::Integer,
		{
			PhysicsField(TEXT("LinearForce"),            Field_Output_Vector,  Vector_LinearForce),
			PhysicsField(TEXT("LinearVelocity"),         Field_Output_Vector,  Vector_LinearVelocity),
			PhysicsField(TEXT("AngularVelocity"),        Field_Output_Vector,  Vector_AngularVelocity),
			PhysicsField(TEXT("AngularTorque"),          Field_Output_Vector,  Vector_AngularTorque),
			PhysicsField(TEXT("PositionTarget"),         Field_Output_Vector,  Vector_PositionTarget),
			PhysicsField(TEXT("InitialLinearVelocity"),  Field_Output_Vector,  Vector_InitialLinearVelocity),
			PhysicsField(TEXT("InitialAngularVelocity"), Field_Output_Vector,  Vector_InitialAngularVelocity),
			PhysicsField(TEXT("LinearImpulse"),          Field_Output_Vector,  Vector_LinearImpulse),
			PhysicsField(TEXT("ExternalClusterStrain"),  Field_Output_Scalar,  Scalar_ExternalClusterStrain),
			PhysicsField(TEXT("Kill"),                   Field_Output_Scalar,  Scalar_Kill),
			PhysicsField(TEXT("DisableThreshold"),       Field_Output_Scalar,  Scalar_DisableThreshold),
			PhysicsField(TEXT("SleepingThreshold"),      Field_Output_Scalar,  Scalar_SleepingThreshold),
			PhysicsField(TEXT("InternalClusterStrain"),  Field_Output_Scalar,  Scalar_InternalClusterStrain),
			PhysicsField(TEXT("DynamicConstraint"),      Field_Output_Scalar,  Scalar_DynamicConstraint),
			PhysicsField(TEXT("DynamicState"),           Field_Output_Integer, Integer_DynamicState),
			PhysicsField(TEXT("ActivateDisabled"),       Field_Output_Integer, Integer_ActivateDisabled),
			PhysicsField(TEXT("CollisionGroup"),         Field_Output_Integer, Integer_CollisionGroup),
			PhysicsField(TEXT("PositionAnimated"),       Field_Output_Integer, Integer_PositionAnimated),
			PhysicsField(TEXT("PositionStatic"),         Field_Output_Integer, Integer_PositionStatic),
		} });
		E.Add({ TEXT("ESpeedTreeGeometry"), MIR::EScalarKind::Integer,
		{
			Value(TEXT("Branch"),     STG_Branch),
			Value(TEXT("Frond"),      STG_Frond),
			Value(TEXT("Leaf"),       STG_Leaf),
			Value(TEXT("FacingLeaf"), STG_FacingLeaf),
			Value(TEXT("Billboard"),  STG_Billboard),
		} });
		E.Add({ TEXT("ESpeedTreeWind"), MIR::EScalarKind::Integer,
		{
			Value(TEXT("None"),     STW_None),
			Value(TEXT("Fastest"),  STW_Fastest),
			Value(TEXT("Fast"),     STW_Fast),
			Value(TEXT("Better"),   STW_Better),
			Value(TEXT("Best"),     STW_Best),
			Value(TEXT("Palm"),     STW_Palm),
			Value(TEXT("BestPlus"), STW_BestPlus),
		} });
		E.Add({ TEXT("ESpeedTreeLOD"), MIR::EScalarKind::Integer,
		{
			Value(TEXT("Pop"),    STLOD_Pop),
			Value(TEXT("Smooth"), STLOD_Smooth),
		} });
		E.Add({ TEXT("EShadingModel"), MIR::EScalarKind::Integer,
		{
			Value(TEXT("DefaultLit"),        MSM_DefaultLit),
			Value(TEXT("Subsurface"),        MSM_Subsurface),
			Value(TEXT("PreintegratedSkin"), MSM_PreintegratedSkin),
			Value(TEXT("ClearCoat"),         MSM_ClearCoat),
			Value(TEXT("SubsurfaceProfile"), MSM_SubsurfaceProfile),
			Value(TEXT("TwoSidedFoliage"),   MSM_TwoSidedFoliage),
			Value(TEXT("Hair"),              MSM_Hair),
			Value(TEXT("Cloth"),             MSM_Cloth),
			Value(TEXT("Eye"),               MSM_Eye),
		} });
		E.Add({ TEXT("ESceneUV"), MIR::EScalarKind::Integer,
		{
			Value(TEXT("Viewport"),       0),
			Value(TEXT("OffsetFraction"), 1),
		} });
		return E;
	}();
	return Enums;
}

// The builtin enum named Name, null if none.
static const FEnumDesc* FindBuiltinEnum(FStringView Name)
{
	return GetBuiltinEnums().FindByPredicate([Name](const FEnumDesc& Enum) { return Name.Equals(Enum.Name, ESearchCase::CaseSensitive); });
}

// The types of the declarations of builtins.
namespace Types
{
	static MIR::FType Bool() { return MIR::FType::MakeBoolScalar(); }
	static MIR::FType Int() { return MIR::FType::MakeIntScalar(); }
	static MIR::FType Float() { return MIR::FType::MakeFloatScalar(); }
	static MIR::FType Float2() { return MIR::FType::MakeFloatVector(2); }
	static MIR::FType Float3() { return MIR::FType::MakeFloatVector(3); }
	static MIR::FType Float4() { return MIR::FType::MakeFloatVector(4); }
	static MIR::FType Double3() { return MIR::FType::MakeVector(MIR::EScalarKind::Double, 3); }
}

// What a call of Function may read: what the function reads, and what the builtins its optional arguments default to do
// (see FUMSLParam::DefaultsToValue), as a call may omit them.
EUMSLBuiltinUsage GetUsage(const FUMSLFunction& Function)
{
	EUMSLBuiltinUsage Usage = Function.Usage;
	for (const FUMSLParam& Param : Function.Signature->Params)
	{
		if (Param.DefaultFunction && *Param.DefaultFunction)
		{
			Usage |= GetUsage(**Param.DefaultFunction);
		}
	}
	return Usage;
}

// The mip a sampling method of MipMode samples, whose arguments after the object and the coordinates, Args[2] on, are a
// mip level or bias, or the two derivatives of the coordinates.
static FMaterialEmitter::FTextureSampleMip GetSampleMip(FUMSLArguments Args, ETextureMipValueMode MipMode)
{
	FMaterialEmitter::FTextureSampleMip Mip;
	Mip.Mode = MipMode;
	if (MipMode == TMVM_MipLevel || MipMode == TMVM_MipBias)
	{
		Mip.Value = Args[2];
	}
	else if (MipMode == TMVM_Derivative)
	{
		Mip.Ddx = Args[2];
		Mip.Ddy = Args[3];
	}
	return Mip;
}

// A family of sampling methods of an object: Name samples with automatic mip selection, NameLevel a mip level, NameBias
// with a bias of the automatic selection and NameGrad with screen-space derivatives, e.g. Sample, SampleLevel, SampleBias
// and SampleGrad (see AddSampleMethods).
struct FSampleMethods
{
	const TCHAR* Name = TEXT("Sample");

	// What the methods return; their parameters are the ones below.
	FUMSLFunctionSignature Signature;

	// The object, the coordinates, the ones of the automatic method if they differ, e.g. to default them, the type of the
	// two derivatives, and the parameters after the mip arguments.
	FUMSLParam Object;
	FUMSLParam Coordinates;
	TOptional<FUMSLParam> AutomaticCoordinates;
	FUMSLParam Derivative;
	TArray<FUMSLParam> Trailing;

	// See FUMSLFunction::bSamplesChannels.
	bool bSamplesChannels = false;
};

// Adds the family of sampling methods Methods to M, which Emit emits from the arguments of a call and the mode of its mip,
// e.g. [](FMaterialEmitter& Em, FUMSLArguments Args, ETextureMipValueMode MipMode) { ... }. Their arguments after the
// object and the coordinates are the mip level or bias, or the derivatives, if the mode takes them (see GetSampleMip).
template <typename TEmit>
static void AddSampleMethods(FFunctionTable& M, const FSampleMethods& Methods, TEmit Emit)
{
	using namespace Types;
	FUMSLParam Ddx = Methods.Derivative;
	FUMSLParam Ddy = Methods.Derivative;
	Ddx.Name = TEXT("ddx");
	Ddy.Name = TEXT("ddy");

	struct FMode
	{
		const TCHAR* Suffix;
		ETextureMipValueMode MipMode;
		TArray<FUMSLParam> MipParams;
	};
	const FMode Modes[] =
	{
		{ TEXT(""),      TMVM_None,       {} },
		{ TEXT("Level"), TMVM_MipLevel,   { FUMSLParam::Of(TEXT("level"), Float()) } },
		{ TEXT("Bias"),  TMVM_MipBias,    { FUMSLParam::Of(TEXT("bias"), Float()) } },
		{ TEXT("Grad"),  TMVM_Derivative, { Ddx, Ddy } },
	};
	for (const FMode& Mode : Modes)
	{
		FUMSLFunctionSignature Signature = Methods.Signature;
		Signature.Params = { Methods.Object, Mode.MipMode == TMVM_None && Methods.AutomaticCoordinates ? *Methods.AutomaticCoordinates : Methods.Coordinates };
		Signature.Params.Append(Mode.MipParams);
		Signature.Params.Append(Methods.Trailing);

		M.Add(M.Store(FString(Methods.Name) + Mode.Suffix), MoveTemp(Signature), [Emit, MipMode = Mode.MipMode](FMaterialEmitter& Em, FUMSLArguments Args)
		{
			return Emit(Em, Args, MipMode);
		}, EUMSLFunctionKind::Method);
		M.Functions.Last().bSamplesChannels = Methods.bSamplesChannels;
	}
}

// Emits TransformVector(V, From, To) or TransformPosition(P, From, To, TileSize, Alpha), whose spaces are the constant
// values of ESpace Args[1] and Args[2]. The tile size is the one of the periodic world space, the interpolation alpha
// the one of the first person space; they are ignored if neither space is. A vector or a position is of any type, e.g.
// a height in tangent space or a position with large world coordinates.
static FValueRef EmitTransform(FMaterialEmitter& Em, FUMSLArguments Args, bool bIsPosition)
{
	const EMaterialCommonBasis Source = static_cast<EMaterialCommonBasis>(*Args[1]->TryGetConstantInteger());
	const EMaterialCommonBasis Dest = static_cast<EMaterialCommonBasis>(*Args[2]->TryGetConstantInteger());
	const FEnumDesc& Space = *FindBuiltinEnum(TEXT("ESpace"));
	for (const EMaterialCommonBasis Basis : { Source, Dest })
	{
		// The bases of the Transform expression.
		const bool bIsVectorBasis = Basis == MCB_Tangent || Basis == MCB_Local || Basis == MCB_World || Basis == MCB_View || Basis == MCB_Camera || Basis == MCB_Instance;
		if (!bIsPosition && !bIsVectorBasis)
		{
			const FUMSLEnumValue* Value = Space.Values.FindByPredicate([Basis](const FUMSLEnumValue& Candidate) { return Candidate.Value == static_cast<double>(Basis); });
			return Em.Errorf(TEXT("TransformVector transforms vectors between the Tangent, Local, World, View, Camera and Instance spaces, not '%s'; transform positions with TransformPosition."), *Space.SpellValue(*Value));
		}
	}

	const bool bNeedsTileSize = bIsPosition && (Source == MCB_PeriodicWorld || Dest == MCB_PeriodicWorld);
	const bool bNeedsAlpha = bIsPosition && (Source == MCB_FirstPerson || Dest == MCB_FirstPerson);
	return Em.TransformVector(Args[0], Source, Dest, bIsPosition, bNeedsTileSize ? Args[3] : FValueRef{}, bNeedsAlpha ? Args[4] : FValueRef{});
}

// Whether Texture is a texture of a collection, virtual or not, which has no sampler of its own.
static bool IsTextureOfCollection(FValueRef Texture)
{
	return Texture->IsA(MIR::VK_TextureFromCollection) || MaterialTranslation::IsTextureFromVirtualCollection(Texture);
}

// Emits a sampling method call of a texture, e.g. Tex.SampleLevel(UV, Level). Args are the texture, the coordinates, the
// mip level or bias, or the two derivatives, if MipMode takes them, and the sampler source. Sampled like a Texture Sample
// expression with its default settings, including the view mip bias.
static FValueRef EmitTextureSample(FMaterialEmitter& Em, FUMSLArguments Args, ETextureMipValueMode MipMode, ETextureGatherMode GatherMode)
{
	const FValueRef Texture = Args[0];
	const ESamplerSourceMode SamplerSource = static_cast<ESamplerSourceMode>(*Args.Last()->TryGetConstantInteger());

	const FMaterialEmitter::FTextureSampleParams Options
	{
		.Mip = GetSampleMip(Args, MipMode),
		.GatherMode = GatherMode,
		.SamplerSourceMode = SamplerSource,
		.bAutomaticViewMipBias = true,
	};
	return Em.SampleTexture(Texture, Args[1], Options);
}

// The sampling methods of textures. The coordinates and derivatives are of any type, as their components are those of the
// type of the texture, e.g. two for a Texture2D, and they may have large world coordinates. The sampler is the one of the
// texture asset by default; a texture of a collection, which has none, takes a shared wrapping one. Gather reads red, like
// in HLSL.
static TConstArrayView<FUMSLFunction> GetTextureMethods()
{
	static const FFunctionTable Methods = []()
	{
		using namespace Types;
		const FUMSLParam Texture = FUMSLParam::Any(TEXT("texture"));
		const FUMSLParam UV = FUMSLParam::Any(TEXT("uv"));
		const FUMSLParam Sampler = FUMSLParam::OfEnum(TEXT("sampler"), *FindBuiltinEnum(TEXT("ESamplerSource"))).Const().DefaultsWith([](FMaterialEmitter& Em, FUMSLArguments Args)
		{
			return Em.ConstantInt(IsTextureOfCollection(Args[0]) ? SSM_Wrap_WorldGroupSettings : SSM_FromTextureAsset);
		});

		// Like an unconnected UV of a Texture Sample expression, the coordinates of a 2D texture default to the first UVs.
		const FUMSLParam DefaultedUV = UV.DefaultsWith([](FMaterialEmitter& Em, FUMSLArguments Args) -> FValueRef
		{
			const MIR::FType Type = Args[0]->Type;
			if (Type == MIR::FType::MakeTextureCube() || Type == MIR::FType::MakeTextureCubeArray() || Type == MIR::FType::MakeTexture2DArray() || Type == MIR::FType::MakeTexture3D())
			{
				return Em.Errorf(TEXT("Only 2D textures sample at UE::TexCoord(0) by default; pass the coordinates of the '%s'."), *FUMSLType(Type).GetSpelling());
			}
			return Em.TexCoord(0);
		}, TEXT("UE::TexCoord(0)"));

		// A sample keeps the names the host gives the channels of the texture; a gather reads one channel of four texels.
		FFunctionTable M;
		AddSampleMethods(M, {
			.Signature = { .ReturnType = Float4() },
			.Object = Texture,
			.Coordinates = UV,
			.AutomaticCoordinates = DefaultedUV,
			.Derivative = FUMSLParam::Any({}),
			.Trailing = { Sampler },
			.bSamplesChannels = true,
		}, [](FMaterialEmitter& Em, FUMSLArguments Args, ETextureMipValueMode MipMode)
		{
			return EmitTextureSample(Em, Args, MipMode, TGM_None);
		});

		auto AddGather = [&M, &Texture, &DefaultedUV, &Sampler](const TCHAR* Name, ETextureGatherMode GatherMode)
		{
			M.Add(Name, { .ReturnType = Float4(), .Params = { Texture, DefaultedUV, Sampler } }, [GatherMode](FMaterialEmitter& Em, FUMSLArguments Args)
			{
				return EmitTextureSample(Em, Args, TMVM_None, GatherMode);
			}, EUMSLFunctionKind::Method);
		};
		AddGather(TEXT("Gather"),      TGM_Red);
		AddGather(TEXT("GatherRed"),   TGM_Red);
		AddGather(TEXT("GatherGreen"), TGM_Green);
		AddGather(TEXT("GatherBlue"),  TGM_Blue);
		AddGather(TEXT("GatherAlpha"), TGM_Alpha);

		// The size, the texel size and the resident size of the texture, like the Texture Property expression: a float2 for a
		// 2D texture, a float3 for an array or a volume.
		auto AddProperty = [&M](const TCHAR* Name, FValueRef (FMaterialEmitter::*EmitProperty)(FValueRef))
		{
			M.Add(Name, { .Params = { FUMSLParam::Any(TEXT("texture")) } }, [EmitProperty](FMaterialEmitter& Em, FUMSLArguments Args)
			{
				return (Em.*EmitProperty)(Args[0]);
			}, EUMSLFunctionKind::Property);
		};
		AddProperty(TEXT("Size"),         &FMaterialEmitter::TextureSize);
		AddProperty(TEXT("TexelSize"),    &FMaterialEmitter::TextureTexelSize);
		AddProperty(TEXT("ResidentSize"), &FMaterialEmitter::TextureResidentSize);
		return M;
	}();
	return Methods.Functions;
}

// The struct of the two sets of attributes a sparse volume texture holds, which its samples return. Shared by every
// module, as its attributes never change.
static const MIR::FAggregate* GetSparseVolumeTextureSampleAggregate()
{
	static MIR::FAggregateAttribute Attributes[] =
	{
		{ .Name = TEXT("AttributesA"), .Type = MIR::FType::MakeFloatVector(4) },
		{ .Name = TEXT("AttributesB"), .Type = MIR::FType::MakeFloatVector(4) },
	};
	static const MIR::FAggregate Aggregate = MIR::FAggregate::Declare(TEXT("FSparseVolumeTextureSample"), Attributes);
	return &Aggregate;
}

// Emits a sampling method call of a sparse volume texture, e.g. Smoke.SampleLevel(UVW, Level): a struct of the two sets of
// attributes the texture holds, AttributesA and AttributesB. Args are the texture, the UVW, the mip level or bias, or the
// two derivatives, if MipMode takes them, and the sampler source.
static FValueRef EmitSparseVolumeTextureSample(FMaterialEmitter& Em, FUMSLArguments Args, ETextureMipValueMode MipMode)
{
	const FMaterialEmitter::FTextureSampleMip Mip = GetSampleMip(Args, MipMode);
	const ESamplerSourceMode SamplerSource = static_cast<ESamplerSourceMode>(*Args.Last()->TryGetConstantInteger());
	const FValueRef Samples[] =
	{
		MaterialTranslation::EmitSparseVolumeTextureSample(Em, Args[0], Args[1], Mip, 0, SamplerSource),
		MaterialTranslation::EmitSparseVolumeTextureSample(Em, Args[0], Args[1], Mip, 1, SamplerSource),
	};
	return Em.Aggregate(GetSparseVolumeTextureSampleAggregate(), {}, Samples);
}

// The sampling methods of sparse volume textures, which sample both sets of attributes the texture holds. Sample samples
// at the UVW of the pixel in the local bounds of the object by default.
static TConstArrayView<FUMSLFunction> GetSparseVolumeTextureMethods()
{
	static const FFunctionTable Methods = []()
	{
		using namespace Types;
		const FUMSLParam Texture = FUMSLParam::Any(TEXT("texture"));
		const FUMSLParam UVW = FUMSLParam::Of(TEXT("uvw"), Float3());
		const FUMSLParam Sampler = FUMSLParam::OfEnum(TEXT("sampler"), *FindBuiltinEnum(TEXT("ESamplerSource"))).Const().DefaultsWith([](FMaterialEmitter& Em, FUMSLArguments)
		{
			return Em.ConstantInt(SSM_FromTextureAsset);
		});

		FFunctionTable M;
		AddSampleMethods(M, {
			.Signature = { .ReturnType = MIR::FType::MakeAggregate(GetSparseVolumeTextureSampleAggregate()) },
			.Object = Texture,
			.Coordinates = UVW,
			.AutomaticCoordinates = UVW.DefaultsToValue(TEXT("UE::ObjectLocalBoundsUVW")),
			.Derivative = FUMSLParam::Of({}, Float3()),
			.Trailing = { Sampler },
		}, EmitSparseVolumeTextureSample);
		return M;
	}();
	return Methods.Functions;
}

// The properties of texture collections: Count, the number of textures they hold.
static TConstArrayView<FUMSLFunction> GetTextureCollectionMembers()
{
	static const FFunctionTable Members = []()
	{
		FFunctionTable M;
		M.Add(TEXT("Count"), { .ReturnType = Types::Int(), .Params = { FUMSLParam::Any(TEXT("collection")) } }, [](FMaterialEmitter& Em, FUMSLArguments Args)
		{
			return Em.TextureCollectionCount(Args[0]);
		}, EUMSLFunctionKind::Property);
		return M;
	}();
	return Members.Functions;
}

// The methods and properties of the scene textures (see UE::SceneTexture and UE::UserSceneTexture).
static TConstArrayView<FUMSLFunction> GetSceneTextureMembers()
{
	static const FFunctionTable Members = []()
	{
		using namespace Types;
		FFunctionTable M;
		const FUMSLParam Texture = FUMSLParam::Any(TEXT("texture"));
		M.Add(TEXT("Sample"), { .ReturnType = Float4(), .Params = { Texture, FUMSLParam::Of(TEXT("uv"), Float2()).Optional(),
			FUMSLParam::Of(TEXT("filtered"), Bool()).Const().DefaultsWith([](FMaterialEmitter& Em, FUMSLArguments) { return Em.ConstantBool(false); }, TEXT("false")) } },
			[](FMaterialEmitter& Em, FUMSLArguments Args) { return MaterialTranslation::EmitSceneTextureSample(Em, Args[0], Args[1], *Args[2]->TryGetConstantBool()); }, EUMSLFunctionKind::Method);
		M.Add(TEXT("Size"), { .ReturnType = Float2(), .Params = { Texture } },
			[](FMaterialEmitter& Em, FUMSLArguments Args) { return Em.Swizzle(MaterialTranslation::EmitSceneTextureViewSize(Em, Args[0]), MIR::FSwizzleMask::XY()); }, EUMSLFunctionKind::Property);
		M.Add(TEXT("TexelSize"), { .ReturnType = Float2(), .Params = { Texture } },
			[](FMaterialEmitter& Em, FUMSLArguments Args) { return Em.Swizzle(MaterialTranslation::EmitSceneTextureViewSize(Em, Args[0]), MIR::FSwizzleMask::ZW()); }, EUMSLFunctionKind::Property);
		return M;
	}();
	return Members.Functions;
}

// The object of Kind Value is, the receiver of one of its methods. Null if it is no object of the frontend, which OutError
// reports; MIR never selects objects as the shader runs, so the object is always known.
static const FMaterialObject* GetReceiverObject(FMaterialEmitter& Em, FValueRef Value, EMaterialObject Kind, FValueRef& OutError)
{
	const FMaterialObject* Object = MaterialTranslation::GetObject(Value, Kind);
	if (!Object)
	{
		OutError = Em.Errorf(TEXT("The %s sampled must be known when the code is compiled, not chosen as it runs."), *MaterialTranslation::GetObjectType(Kind).GetSpelling());
	}
	return Object;
}

// Emits a sampling method call of a runtime virtual texture, e.g. Landscape.Sample(UV): a struct of the values the texture
// holds, like the outputs of a Runtime Virtual Texture Sample expression. Args are the texture, the UV, or the absolute
// world position if bWorldPosition, then the mip arguments of MipMode.
static FValueRef EmitRuntimeVirtualTextureSample(FMaterialEmitter& Em, FUMSLArguments Args, ETextureMipValueMode MipMode, bool bWorldPosition)
{
	FValueRef Error;
	const FMaterialObject* Object = GetReceiverObject(Em, Args[0], EMaterialObject::RuntimeVirtualTexture, Error);
	if (!Object)
	{
		return Error;
	}

	URuntimeVirtualTexture* const Texture = CastChecked<URuntimeVirtualTexture>(Object->Asset);
	MaterialTranslation::FRuntimeVirtualTextureSampleParams Params
	{
		.Name = Object->ParameterName,
		.Texture = Texture,
		.MaterialType = Texture->GetMaterialType(),
		.bSinglePhysicalSpace = Texture->GetSinglePhysicalSpace(),
		.Coordinates = Args[1],
		.bWorldPosition = bWorldPosition,
		.Mip = GetSampleMip(Args, MipMode),
		.bWorldDerivatives = bWorldPosition && MipMode == TMVM_Derivative,
	};
	return MaterialTranslation::EmitRuntimeVirtualTextureSample(Em, Params);
}

// The sampling methods of runtime virtual textures: the Sample methods sample at a UV, the SampleWorld ones at an absolute
// world position, by default the one of the pixel.
static TConstArrayView<FUMSLFunction> GetRuntimeVirtualTextureMethods()
{
	static const FFunctionTable Methods = []()
	{
		using namespace Types;
		const FUMSLParam Texture = FUMSLParam::Any(TEXT("texture"));
		const FUMSLParam UV = FUMSLParam::Of(TEXT("uv"), Float2());
		const FUMSLParam Position = FUMSLParam::Of(TEXT("position"), Double3());
		const MIR::FType Sample = MIR::FType::MakeAggregate(MaterialTranslation::GetRuntimeVirtualTextureSampleAggregate());

		FFunctionTable M;
		AddSampleMethods(M, {
			.Signature = { .ReturnType = Sample },
			.Object = Texture,
			.Coordinates = UV,
			.Derivative = FUMSLParam::Of({}, Float2()),
		}, [](FMaterialEmitter& Em, FUMSLArguments Args, ETextureMipValueMode MipMode)
		{
			return EmitRuntimeVirtualTextureSample(Em, Args, MipMode, false);
		});
		AddSampleMethods(M, {
			.Name = TEXT("SampleWorld"),
			.Signature = { .ReturnType = Sample },
			.Object = Texture,
			.Coordinates = Position,
			.AutomaticCoordinates = Position.DefaultsToValue(TEXT("UE::Position()")),
			.Derivative = FUMSLParam::Of({}, Float3()),
		}, [](FMaterialEmitter& Em, FUMSLArguments Args, ETextureMipValueMode MipMode)
		{
			return EmitRuntimeVirtualTextureSample(Em, Args, MipMode, true);
		});
		return M;
	}();
	return Methods.Functions;
}

// Emits a sampling method call of a material cache tag, e.g. Surface.Sample(UV) or Surface.SampleWorld(Position, Field): a
// struct of the values the tag holds, like the outputs of a Material Cache expression sampling the cache. Args are the
// tag, the UV, or the absolute world position if bPosition, the mip arguments of MipMode, the source, then the options of
// a sample at a position.
static FValueRef EmitMaterialCacheTagSample(FMaterialEmitter& Em, FUMSLArguments Args, ETextureMipValueMode MipMode, bool bPosition)
{
	FValueRef Error;
	const FMaterialObject* Object = GetReceiverObject(Em, Args[0], EMaterialObject::MaterialCacheTag, Error);
	if (!Object)
	{
		return Error;
	}

	MaterialTranslation::FMaterialCacheSampleParams Params;
	Params.Coordinates = Args[1];
	Params.bPosition = bPosition;
	Params.Mip = GetSampleMip(Args, MipMode);
	const int32 SourceIndex = Args.Num() - (bPosition ? 2 : 1);
	if (const FValueRef SourceError = MaterialTranslation::SetMaterialCacheSampleSource(Em, Params, Args[SourceIndex], bPosition ? Args.Last() : FValueRef{}))
	{
		return SourceError;
	}

	TArray<FMaterialCacheAttributeDecl> Attributes;
	FMaterialCacheTagLayout Layout;
	UMaterialCacheVirtualTextureTag::GetLayout(Cast<UMaterialCacheVirtualTextureTag>(Object->Asset), Attributes, Layout);
	Params.TagLayout = &Layout;
	Params.Attributes = Attributes;
	Params.bGeometricNormal = HasMaterialCacheGeometricNormal(Layout);
	return MaterialTranslation::EmitMaterialCacheSample(Em, Params);
}

// The sampling methods of material cache tags: the Sample methods sample at a UV, the SampleWorld ones at an absolute world
// position, by default the one of the pixel. They sample the cache of the source, or of the shaded primitive by default.
static TConstArrayView<FUMSLFunction> GetMaterialCacheTagMethods()
{
	static const FFunctionTable Methods = []()
	{
		using namespace Types;
		const FUMSLParam Tag = FUMSLParam::Any(TEXT("tag"));
		const FUMSLParam UV = FUMSLParam::Of(TEXT("uv"), Float2());
		const FUMSLParam Position = FUMSLParam::Of(TEXT("position"), Double3());
		// The source: a field, or e.g. UE::CachePrimitive(Id); the shaded primitive by default. The samples at a position
		// take options too, e.g. { .AnalyticField = true }.
		const FUMSLParam Source = FUMSLParam::Any(TEXT("source")).Optional();
		const FUMSLParam Options = FUMSLParam::Of(TEXT("options"), FUMSLType{ MIR::FType::MakeAggregate(MaterialTranslation::GetMaterialCacheOptionsAggregate()) }).Const()
			.DefaultsWith([](FMaterialEmitter& Em, FUMSLArguments) { return Em.Aggregate(MaterialTranslation::GetMaterialCacheOptionsAggregate()); }, TEXT("{}"));

		// The struct of a sample is the one of the attributes of the tag.
		const FUMSLFunctionSignature Signature = { .ReturnTypeName = TEXT("FMaterialCacheSample") };
		FFunctionTable M;
		AddSampleMethods(M, {
			.Signature = Signature,
			.Object = Tag,
			.Coordinates = UV,
			.Derivative = FUMSLParam::Of({}, Float2()),
			.Trailing = { Source },
		}, [](FMaterialEmitter& Em, FUMSLArguments Args, ETextureMipValueMode MipMode)
		{
			return EmitMaterialCacheTagSample(Em, Args, MipMode, false);
		});
		const int32 FirstWorldMethod = M.Functions.Num();
		AddSampleMethods(M, {
			.Name = TEXT("SampleWorld"),
			.Signature = Signature,
			.Object = Tag,
			.Coordinates = Position,
			.AutomaticCoordinates = Position.DefaultsToValue(TEXT("UE::Position()")),
			.Derivative = FUMSLParam::Of({}, Float2()),
			.Trailing = { Source, Options },
		}, [](FMaterialEmitter& Em, FUMSLArguments Args, ETextureMipValueMode MipMode)
		{
			return EmitMaterialCacheTagSample(Em, Args, MipMode, true);
		});

		// Without a source, a sample at a position reads the field the shaded primitive binds automatically. The usage is
		// counted by the name of the method, so a sample with a source counts too, which only binds the field.
		for (int32 Index = FirstWorldMethod; Index < M.Functions.Num(); ++Index)
		{
			M.Functions[Index].Usage |= EUMSLBuiltinUsage::MaterialCacheAutoField;
		}
		return M;
	}();
	return Methods.Functions;
}

// The methods of the rows of curve atlases: Sample, the color of the curve of the row at a time.
static TConstArrayView<FUMSLFunction> GetCurveAtlasRowMethods()
{
	static const FFunctionTable Methods = []()
	{
		using namespace Types;
		FFunctionTable M;
		M.Add(TEXT("Sample"), { .ReturnType = Float4(), .Params = { FUMSLParam::Any(TEXT("row")), FUMSLParam::Of(TEXT("time"), Float()) } }, [](FMaterialEmitter& Em, FUMSLArguments Args)
		{
			FValueRef Error;
			const FMaterialObject* Row = GetReceiverObject(Em, Args[0], EMaterialObject::CurveAtlasRow, Error);
			return Row ? Em.SampleCurveAtlas(CastChecked<UCurveLinearColorAtlas>(Row->Asset), Row->Value, Args[1], Row->Precision) : Error;
		}, EUMSLFunctionKind::Method);
		return M;
	}();
	return Methods.Functions;
}

// Reads the parameter named Member of the parameter collection CollectionValue, e.g. WindSpeed in Weather.WindSpeed.
static FValueRef ReadParameterCollectionMember(FMaterialEmitter& Em, FValueRef CollectionValue, FStringView Member)
{
	const FMaterialObject* Object = MaterialTranslation::GetObject(CollectionValue, EMaterialObject::ParameterCollection);
	UMaterialParameterCollection* Collection = Object ? Cast<UMaterialParameterCollection>(Object->Asset) : nullptr;
	if (!Collection)
	{
		return Em.Errorf(TEXT("The parameters of this parameter collection can't be read."));
	}

	// A name that isn't a name of the engine yet is the name of no parameter.
	const FName ParameterName(Member, FNAME_Find);
	const FGuid ParameterId = ParameterName.IsNone() ? FGuid() : Collection->GetParameterId(ParameterName);
	if (!ParameterId.IsValid())
	{
		return Em.Errorf(TEXT("Parameter collection '%s' has no parameter '%.*s'."), *Collection->GetName(), Member.Len(), Member.GetData());
	}
	return Em.ParameterCollectionMember(Collection, ParameterId);
}

// Reads the texture at Index of the texture collection Collection, e.g. Decals[i]: a Texture2D, the most common type of
// texture of collections; a conversion reads another, e.g. TextureCube(Decals[i]).
static FValueRef ReadTextureCollectionElement(FMaterialEmitter& Em, FValueRef Collection, FValueRef Index)
{
	if (!Index->Type.IsScalar())
	{
		return Em.Errorf(TEXT("The index of a texture collection must be a scalar, got '%s'."), *Index->Type.GetSpelling());
	}
	return Em.TextureFromCollection(Collection, Em.CastToInt(Index, 1), MIR::FType::MakeTexture2D());
}

void FUMSLBuiltins::DeclareTypes()
{
	FScope& EngineScope = Engine->MemberScope;
	auto Declare = [this](FScope& Scope, FTypeSymbol& Type)
	{
		checkf(!Scope.Find(Type.Name), TEXT("Type '%.*s' declared twice."), Type.Name.Len(), Type.Name.GetData());
		Types.Add(&DeclareType(Scope, Type));
	};
	auto DeclareObject = [this, &Declare](FScope& Scope, const FObjectTypeDesc& Desc)
	{
		Declare(Scope, *Owned.New<FObjectTypeSymbol>(Desc));
	};

	for (const FEnumDesc& Enum : GetBuiltinEnums())
	{
		Declare(EngineScope, *Owned.New<FEnumTypeSymbol>(Enum.Name, Enum));
	}

	// The objects of HLSL, global. The first type declared that a MIR type is of names it, so the family of the virtual
	// textures comes after the mesh paint ones.
	const TConstArrayView<FUMSLFunction> TextureMethods = GetTextureMethods();
	DeclareObject(GlobalScope, { .Name = TEXT("Texture2D"),               .Type = MIR::FType::MakeTexture2D(),               .Methods = TextureMethods });
	DeclareObject(GlobalScope, { .Name = TEXT("TextureCube"),             .Type = MIR::FType::MakeTextureCube(),             .Methods = TextureMethods });
	DeclareObject(GlobalScope, { .Name = TEXT("Texture2DArray"),          .Type = MIR::FType::MakeTexture2DArray(),          .Methods = TextureMethods });
	DeclareObject(GlobalScope, { .Name = TEXT("TextureCubeArray"),        .Type = MIR::FType::MakeTextureCubeArray(),        .Methods = TextureMethods });
	DeclareObject(GlobalScope, { .Name = TEXT("Texture3D"),               .Type = MIR::FType::MakeTexture3D(),               .Methods = TextureMethods });
	DeclareObject(GlobalScope, { .Name = TEXT("TextureExternal"),         .Type = MIR::FType::MakeTextureExternal(),         .Methods = TextureMethods });
	DeclareObject(GlobalScope, { .Name = TEXT("MeshPaintVirtualTexture"), .Type = MaterialTranslation::GetMeshPaintVirtualTextureType(), .Methods = TextureMethods });
	DeclareObject(GlobalScope, { .Name = TEXT("VirtualTexture"),          .Type = MaterialTranslation::GetVirtualTextureType(), .Accepts = &MaterialTranslation::IsVirtualTextureType, .Methods = TextureMethods });
	DeclareObject(GlobalScope, { .Name = TEXT("TextureCollection"),       .Type = MIR::FType::MakeTextureCollection(),       .Accepts = &IsTextureCollectionType, .Methods = GetTextureCollectionMembers(), .ReadElement = &ReadTextureCollectionElement });
	DeclareObject(GlobalScope, { .Name = TEXT("SparseVolumeTexture"),     .Type = MIR::FType::MakeSparseVolumeTexture(),     .Methods = GetSparseVolumeTextureMethods() });

	// The strings, constants read while the code is compiled, e.g. names.
	DeclareObject(GlobalScope, { .Name = TEXT("string"), .Type = FUMSLType::String() });

	// The objects of the engine.
	DeclareObject(EngineScope, { .Name = TEXT("FSceneTexture"), .Type = MaterialTranslation::GetSceneTextureType(), .Methods = GetSceneTextureMembers() });
	DeclareObject(EngineScope, { .Name = TEXT("FParameterCollection"), .Type = MaterialTranslation::GetObjectType(EMaterialObject::ParameterCollection), .ReadMember = &ReadParameterCollectionMember });
	DeclareObject(EngineScope, { .Name = TEXT("FMaterialCacheTag"), .Type = MaterialTranslation::GetObjectType(EMaterialObject::MaterialCacheTag), .Methods = GetMaterialCacheTagMethods() });
	DeclareObject(EngineScope, { .Name = TEXT("FRuntimeVirtualTexture"), .Type = MaterialTranslation::GetObjectType(EMaterialObject::RuntimeVirtualTexture), .Methods = GetRuntimeVirtualTextureMethods() });
	DeclareObject(EngineScope, { .Name = TEXT("FCurveAtlasRow"), .Type = MaterialTranslation::GetObjectType(EMaterialObject::CurveAtlasRow), .Methods = GetCurveAtlasRowMethods() });
	DeclareObject(EngineScope, { .Name = TEXT("FMaterialCacheField"), .Type = MaterialTranslation::GetMaterialCacheFieldType() });

	// The structs of the engine, named like their aggregates, whose attributes and defaults they have.
	auto DeclareStruct = [this, &Declare, &EngineScope](const MIR::FAggregate* Aggregate, TArray<const FUMSLEnum*> AttributeEnums = {})
	{
		const FStringView Name = Owned.NewString(Aggregate->Name.ToString());
		Declare(EngineScope, *Owned.New<FStructTypeSymbol>(Name, Aggregate, MoveTemp(AttributeEnums)));
	};
	DeclareStruct(MaterialTranslation::GetNoiseOptionsAggregate(), { FindBuiltinEnum(TEXT("ENoiseFunction")) });
	DeclareStruct(MaterialTranslation::GetMaterialCacheOptionsAggregate());
	DeclareStruct(MaterialTranslation::GetMaterialCacheSourceAggregate());
	DeclareStruct(MaterialTranslation::GetHairAttributesAggregate());
	DeclareStruct(GetSparseVolumeTextureSampleAggregate());
	DeclareStruct(MaterialTranslation::GetRuntimeVirtualTextureSampleAggregate());
}

FUMSLBuiltins::FUMSLBuiltins()
{
	using namespace Types;
	TGuardValue<FUMSLBuiltins*> Constructing(UnderConstruction, this);
	Engine = &AddSymbol<FNamespaceSymbol>(GlobalScope, TEXT("UE"));
	AddSymbol<FPinsSymbol>(GlobalScope, TEXT("in"), false);
	AddSymbol<FPinsSymbol>(GlobalScope, TEXT("out"), true);
	DeclareTypes();

	// Declares the intrinsic of Operator, of type ReturnType (any for the type of its operands).
	auto AddIntrinsic = [this](const TCHAR* Name, MIR::EOperator Operator, TArray<FUMSLParam> Params, FUMSLType ReturnType = {})
	{
		check(Params.Num() == MIR::GetOperatorArity(Operator));
		Table.Add(Name, { .ReturnType = ReturnType, .Params = MoveTemp(Params) }, [Operator](FMaterialEmitter& Em, FUMSLArguments Args)
		{
			return Em.Operator(Operator, Args[0], Args.IsValidIndex(1) ? Args[1] : FValueRef{}, Args.IsValidIndex(2) ? Args[2] : FValueRef{});
		});
	};

	// Declares the builtin function Name of Signature, emitted by Emit.
	auto Add = [this](const TCHAR* Name, FUMSLFunctionSignature Signature, auto Emit)
	{
		Table.Add(Name, MoveTemp(Signature), Emit);
	};

	// Declares the builtin value Name of type Type, emitted by EmitValue.
	auto AddValue = [this](const TCHAR* Name, FUMSLType Type, auto EmitValue)
	{
		Table.Add(Name, { .ReturnType = Type }, [EmitValue](FMaterialEmitter& Em, FUMSLArguments) -> FValueRef { return EmitValue(Em); }, EUMSLFunctionKind::Value);
	};

	// Tells what the builtin declared next reads, which a material must know before the code is translated (see
	// GetUMSLCodeUsage).
	auto Uses = [this](EUMSLBuiltinUsage Usage)
	{
		Table.NextUsage = Usage;
	};

	const TArray<FUMSLParam> X = { FUMSLParam::Any(TEXT("x")) };
	const TArray<FUMSLParam> AB = { FUMSLParam::Any(TEXT("a")), FUMSLParam::Any(TEXT("b")) };

	AddIntrinsic(TEXT("abs"),       MIR::UO_Abs,          X);
	AddIntrinsic(TEXT("acos"),      MIR::UO_ACos,         X);
	AddIntrinsic(TEXT("acosfast"),  MIR::UO_ACosFast,     X);
	AddIntrinsic(TEXT("acosh"),     MIR::UO_ACosh,        X);
	AddIntrinsic(TEXT("asin"),      MIR::UO_ASin,         X);
	AddIntrinsic(TEXT("asinfast"),  MIR::UO_ASinFast,     X);
	AddIntrinsic(TEXT("asinh"),     MIR::UO_ASinh,        X);
	AddIntrinsic(TEXT("atan"),      MIR::UO_ATan,         X);
	AddIntrinsic(TEXT("atanfast"),  MIR::UO_ATanFast,     X);
	AddIntrinsic(TEXT("atanh"),     MIR::UO_ATanh,        X);
	AddIntrinsic(TEXT("ceil"),      MIR::UO_Ceil,         X);
	AddIntrinsic(TEXT("cos"),       MIR::UO_Cos,          X);
	AddIntrinsic(TEXT("cosh"),      MIR::UO_Cosh,         X);
	AddIntrinsic(TEXT("exp"),       MIR::UO_Exponential,  X);
	AddIntrinsic(TEXT("exp2"),      MIR::UO_Exponential2, X);
	AddIntrinsic(TEXT("floor"),     MIR::UO_Floor,        X);
	AddIntrinsic(TEXT("frac"),      MIR::UO_Frac,         X);
	AddIntrinsic(TEXT("isfinite"),  MIR::UO_IsFinite,     X, Bool());
	AddIntrinsic(TEXT("isinf"),     MIR::UO_IsInf,        X, Bool());
	AddIntrinsic(TEXT("isnan"),     MIR::UO_IsNan,        X, Bool());
	AddIntrinsic(TEXT("length"),    MIR::UO_Length,       X, Float());
	AddIntrinsic(TEXT("log"),       MIR::UO_Logarithm,    X);
	AddIntrinsic(TEXT("log10"),     MIR::UO_Logarithm10,  X);
	AddIntrinsic(TEXT("log2"),      MIR::UO_Logarithm2,   X);
	AddIntrinsic(TEXT("normalize"), MIR::UO_Normalize,    X);
	AddIntrinsic(TEXT("rcp"),       MIR::UO_Reciprocal,   X);
	AddIntrinsic(TEXT("round"),     MIR::UO_Round,        X);
	AddIntrinsic(TEXT("rsqrt"),     MIR::UO_Rsqrt,        X);
	AddIntrinsic(TEXT("saturate"),  MIR::UO_Saturate,     X);
	AddIntrinsic(TEXT("sign"),      MIR::UO_Sign,         X);
	AddIntrinsic(TEXT("sin"),       MIR::UO_Sin,          X);
	AddIntrinsic(TEXT("sinh"),      MIR::UO_Sinh,         X);
	AddIntrinsic(TEXT("sqrt"),      MIR::UO_Sqrt,         X);
	AddIntrinsic(TEXT("tan"),       MIR::UO_Tan,          X);
	AddIntrinsic(TEXT("tanh"),      MIR::UO_Tanh,         X);
	AddIntrinsic(TEXT("transpose"), MIR::UO_Transpose,    { FUMSLParam::Any(TEXT("m")) });
	AddIntrinsic(TEXT("trunc"),     MIR::UO_Truncate,     X);

	AddIntrinsic(TEXT("atan2"),     MIR::BO_ATan2,        { FUMSLParam::Any(TEXT("y")), FUMSLParam::Any(TEXT("x")) });
	AddIntrinsic(TEXT("atan2fast"), MIR::BO_ATan2Fast,    { FUMSLParam::Any(TEXT("y")), FUMSLParam::Any(TEXT("x")) });
	AddIntrinsic(TEXT("cross"),     MIR::BO_Cross,        AB);
	AddIntrinsic(TEXT("distance"),  MIR::BO_Distance,     AB, Float());
	AddIntrinsic(TEXT("dot"),       MIR::BO_Dot,          AB, Float());
	AddIntrinsic(TEXT("fmod"),      MIR::BO_Fmod,         { FUMSLParam::Any(TEXT("x")), FUMSLParam::Any(TEXT("y")) });
	AddIntrinsic(TEXT("max"),       MIR::BO_Max,          AB);
	AddIntrinsic(TEXT("min"),       MIR::BO_Min,          AB);
	AddIntrinsic(TEXT("pow"),       MIR::BO_Pow,          { FUMSLParam::Any(TEXT("base")), FUMSLParam::Any(TEXT("exponent")) });
	AddIntrinsic(TEXT("step"),      MIR::BO_Step,         { FUMSLParam::Any(TEXT("edge")), FUMSLParam::Any(TEXT("x")) });

	AddIntrinsic(TEXT("clamp"),      MIR::TO_Clamp,      { FUMSLParam::Any(TEXT("x")), FUMSLParam::Any(TEXT("minimum")), FUMSLParam::Any(TEXT("maximum")) });
	AddIntrinsic(TEXT("lerp"),       MIR::TO_Lerp,       { FUMSLParam::Any(TEXT("a")), FUMSLParam::Any(TEXT("b")), FUMSLParam::Any(TEXT("alpha")) });
	AddIntrinsic(TEXT("select"),     MIR::TO_Select,     { FUMSLParam::Any(TEXT("condition")), FUMSLParam::Any(TEXT("a")), FUMSLParam::Any(TEXT("b")) });
	AddIntrinsic(TEXT("smoothstep"), MIR::TO_Smoothstep, { FUMSLParam::Any(TEXT("minimum")), FUMSLParam::Any(TEXT("maximum")), FUMSLParam::Any(TEXT("x")) });

	Add(TEXT("ddx"),     { .Params = { FUMSLParam::Any(TEXT("x")) } }, [](FMaterialEmitter& Em, FUMSLArguments Args) { return Em.PartialDerivative(Args[0], MIR::EDerivativeAxis::X); });
	Add(TEXT("ddy"),     { .Params = { FUMSLParam::Any(TEXT("x")) } }, [](FMaterialEmitter& Em, FUMSLArguments Args) { return Em.PartialDerivative(Args[0], MIR::EDerivativeAxis::Y); });
	Add(TEXT("reflect"), { .Params = { FUMSLParam::Any(TEXT("i")), FUMSLParam::Any(TEXT("n")) } }, [](FMaterialEmitter& Em, FUMSLArguments Args)
	{
		return Em.Subtract(Args[0], Em.Multiply(Em.Multiply(Em.ConstantFloat(2.0f), Em.Operator(MIR::BO_Dot, Args[1], Args[0])), Args[1]));
	});

	const FUMSLParam IncludeOffsets = FUMSLParam::Of(TEXT("includeOffsets"), Bool()).Const().DefaultsWith([](FMaterialEmitter& Em, FUMSLArguments) { return Em.ConstantTrue(); }, TEXT("true"));
	NumIntrinsics = Table.Functions.Num();

	Uses(EUMSLBuiltinUsage::WorldPosition);
	Add(TEXT("Position"), { .Params = { FUMSLParam::OfEnum(TEXT("space"), *FindBuiltinEnum(TEXT("ESpace"))).Const().DefaultsTo(MCB_World), IncludeOffsets } }, [](FMaterialEmitter& Em, FUMSLArguments Args) -> FValueRef
	{
		const bool bIncludeOffsets = *Args[1]->TryGetConstantBool();
		const EPositionIncludedOffsets LocalOffsets = bIncludeOffsets ? EPositionIncludedOffsets::IncludeOffsets : EPositionIncludedOffsets::ExcludeOffsets;
		switch (static_cast<EMaterialCommonBasis>(*Args[0]->TryGetConstantInteger()))
		{
			case MCB_World:           return Em.WorldPosition(bIncludeOffsets ? WPT_Default : WPT_ExcludeAllShaderOffsets);
			case MCB_TranslatedWorld: return Em.WorldPosition(bIncludeOffsets ? WPT_CameraRelative : WPT_CameraRelativeNoOffsets);
			case MCB_Local:           return Em.LocalPosition(ELocalPositionOrigin::Primitive, LocalOffsets);
			case MCB_Instance:        return Em.LocalPosition(ELocalPositionOrigin::Instance, LocalOffsets);
			default:
				return Em.Errorf(TEXT("Positions are in the World, CameraRelativeWorld, Local and Instance spaces; transform them to the others with TransformPosition."));
		}
	});

	for (const TTuple<const TCHAR*, FMaterialEmitter::EActorOrObjectPosition>& Position :
	{
		MakeTuple(TEXT("ActorPosition"), FMaterialEmitter::EActorOrObjectPosition::Actor),
		MakeTuple(TEXT("ObjectPosition"), FMaterialEmitter::EActorOrObjectPosition::Object),
	})
	{
		// The position of the actor counts like the Actor Position expression, which the material tracks.
		const FMaterialEmitter::EActorOrObjectPosition Which = Position.Get<1>();
		Uses(Which == FMaterialEmitter::EActorOrObjectPosition::Actor ? EUMSLBuiltinUsage::WorldPosition : EUMSLBuiltinUsage::None);
		Add(Position.Get<0>(), { .Params = { FUMSLParam::OfEnum(TEXT("space"), *FindBuiltinEnum(TEXT("ESpace"))).Const().DefaultsTo(MCB_World) } }, [Which](FMaterialEmitter& Em, FUMSLArguments Args) -> FValueRef
		{
			switch (static_cast<EMaterialCommonBasis>(*Args[0]->TryGetConstantInteger()))
			{
				case MCB_World:           return Em.ActorOrObjectPosition(Which, EPositionOrigin::Absolute);
				case MCB_TranslatedWorld: return Em.ActorOrObjectPosition(Which, EPositionOrigin::CameraRelative);
				default:
					return Em.Errorf(TEXT("The positions of actors and objects are in the World and CameraRelativeWorld spaces; transform them to the others with TransformPosition."));
			}
		});
	}

	AddValue(TEXT("ObjectLocalBoundsUVW"), Float3(), [](FMaterialEmitter& Em) { return Em.ObjectLocalBoundsUVW(); });

	AddValue(TEXT("CameraPositionWS"),   Double3(), [](FMaterialEmitter& Em) { return Em.ViewProperty(MEVP_WorldSpaceCameraPosition); });
	AddValue(TEXT("ViewPositionWS"),     Double3(), [](FMaterialEmitter& Em) { return Em.ViewProperty(MEVP_WorldSpaceViewPosition); });
	AddValue(TEXT("ViewSize"),           Float2(),  [](FMaterialEmitter& Em) { return Em.ViewProperty(MEVP_ViewSize); });
	AddValue(TEXT("BufferSize"),         Float2(),  [](FMaterialEmitter& Em) { return Em.ViewProperty(MEVP_BufferSize); });
	AddValue(TEXT("ViewportOffset"),     Float2(),  [](FMaterialEmitter& Em) { return Em.ViewProperty(MEVP_ViewportOffset); });
	AddValue(TEXT("FieldOfView"),        Float2(),  [](FMaterialEmitter& Em) { return Em.ViewProperty(MEVP_FieldOfView); });
	AddValue(TEXT("TanHalfFieldOfView"), Float2(),  [](FMaterialEmitter& Em) { return Em.ViewProperty(MEVP_TanHalfFieldOfView); });
	AddValue(TEXT("PreExposure"),        Float(),   [](FMaterialEmitter& Em) { return Em.ViewProperty(MEVP_PreExposure); });
	AddValue(TEXT("NearPlane"),          Float(),   [](FMaterialEmitter& Em) { return Em.ViewProperty(MEVP_NearPlane); });
	AddValue(TEXT("ResolutionFraction"), Float(),   [](FMaterialEmitter& Em) { return Em.ViewProperty(MEVP_ResolutionFraction); });

	AddValue(TEXT("TemporalSampleCount"),                   Float(),  [](FMaterialEmitter& Em) { return Em.ViewProperty(MEVP_TemporalSampleCount); });
	AddValue(TEXT("TemporalSampleIndex"),                   Float(),  [](FMaterialEmitter& Em) { return Em.ViewProperty(MEVP_TemporalSampleIndex); });
	AddValue(TEXT("TemporalSampleOffset"),                  Float2(), [](FMaterialEmitter& Em) { return Em.ViewProperty(MEVP_TemporalSampleOffset); });
	AddValue(TEXT("RuntimeVirtualTextureOutputLevel"),      Float(),  [](FMaterialEmitter& Em) { return Em.ViewProperty(MEVP_RuntimeVirtualTextureOutputLevel); });
	AddValue(TEXT("RuntimeVirtualTextureOutputDerivative"), Float2(), [](FMaterialEmitter& Em) { return Em.ViewProperty(MEVP_RuntimeVirtualTextureOutputDerivative); });
	AddValue(TEXT("RuntimeVirtualTextureMaxLevel"),         Float(),  [](FMaterialEmitter& Em) { return Em.ViewProperty(MEVP_RuntimeVirtualTextureMaxLevel); });
	AddValue(TEXT("PostVolumeUserFlags"),                   Float(),  [](FMaterialEmitter& Em) { return Em.ViewProperty(MEVP_PostVolumeUserFlags); });
	AddValue(TEXT("FirstPersonFieldOfView"),                Float2(), [](FMaterialEmitter& Em) { return Em.ViewProperty(MEVP_FirstPersonFieldOfView); });
	AddValue(TEXT("FirstPersonTanHalfFieldOfView"),         Float2(), [](FMaterialEmitter& Em) { return Em.ViewProperty(MEVP_FirstPersonTanHalfFieldOfView); });
	AddValue(TEXT("FirstPersonScale"),                      Float(),  [](FMaterialEmitter& Em) { return Em.ViewProperty(MEVP_FirstPersonScale); });

	AddValue(TEXT("GameTime"),                        Float(),  [](FMaterialEmitter& Em) { return Em.GameTime(); });
	AddValue(TEXT("RealTime"),                        Float(),  [](FMaterialEmitter& Em) { return Em.RealTime(); });
	AddValue(TEXT("UnMirrored"),                      Float(),  [](FMaterialEmitter& Em) { return Em.UnMirrored(); });
	AddValue(TEXT("StateFrameIndexMod8"),             Int(),    [](FMaterialEmitter& Em) { return Em.StateFrameIndexMod8(); });
	AddValue(TEXT("GIReplaceState"),                  Bool(),   [](FMaterialEmitter& Em) { return Em.GIReplaceState(); });
	AddValue(TEXT("MainDirectionalLightIlluminance"), Float3(), [](FMaterialEmitter& Em) { return Em.MainDirectionalLightIlluminance(); });
	AddValue(TEXT("MainDirectionalLightDirection"),   Float3(), [](FMaterialEmitter& Em) { return Em.MainDirectionalLightDirection(); });
	AddValue(TEXT("DecalDDX"),                        Float2(), [](FMaterialEmitter& Em) { return Em.DecalDDX(); });
	AddValue(TEXT("DecalDDY"),                        Float2(), [](FMaterialEmitter& Em) { return Em.DecalDDY(); });

	AddValue(TEXT("PixelNormalWS"), Float3(), [](FMaterialEmitter& Em) { return Em.PixelNormalWS(); });
	AddValue(TEXT("CameraVectorWS"),     Float3(), [](FMaterialEmitter& Em) { return Em.Builtin(MaterialBuiltins::CameraVector); });
	AddValue(TEXT("ReflectionVectorWS"), Float3(), [](FMaterialEmitter& Em) { return Em.Builtin(MaterialBuiltins::ReflectionVector); });

	Add(TEXT("TexCoord"),            { .ReturnType = Float2(), .Params = { FUMSLParam::Of(TEXT("index"), Int()).Const() } }, [](FMaterialEmitter& Em, FUMSLArguments Args) { return Em.TexCoord(static_cast<int32>(*Args[0]->TryGetConstantInteger())); });
	Add(TEXT("CustomPrimitiveData"), { .ReturnType = Float(),  .Params = { FUMSLParam::Of(TEXT("index"), Int()).Const() } }, [](FMaterialEmitter& Em, FUMSLArguments Args) { return Em.CustomPrimitiveDataFloat1(static_cast<int32>(*Args[0]->TryGetConstantInteger())); });
	Add(TEXT("BlackBody"),           { .ReturnType = Float3(), .Params = { FUMSLParam::Of(TEXT("temperature"), Float()) } }, [](FMaterialEmitter& Em, FUMSLArguments Args) { return Em.BlackBody(Args[0]); });

	Add(TEXT("Fresnel"), { .ReturnType = Float(), .Params =
	{
		FUMSLParam::Of(TEXT("exponent"), Float()).DefaultsTo(5.0),
		FUMSLParam::Of(TEXT("baseReflectFraction"), Float()).DefaultsTo(0.04),
		FUMSLParam::Of(TEXT("normal"), Float3()).DefaultsToValue(TEXT("UE::PixelNormalWS")),
	} }, [](FMaterialEmitter& Em, FUMSLArguments Args) { return Em.Fresnel(Args[2], Args[0], Args[1]); });

	const FEnumDesc& Space = *FindBuiltinEnum(TEXT("ESpace"));
	const FUMSLParam From = FUMSLParam::OfEnum(TEXT("from"), Space).Const();
	const FUMSLParam To = FUMSLParam::OfEnum(TEXT("to"), Space).Const();
	Add(TEXT("TransformVector"), { .ReturnType = Float3(), .Params = { FUMSLParam::Any(TEXT("vector")), From, To } }, [](FMaterialEmitter& Em, FUMSLArguments Args) { return EmitTransform(Em, Args, false); });
	Add(TEXT("TransformPosition"), { .ReturnTypeName = TEXT("auto"), .Params =
	{
		FUMSLParam::Any(TEXT("position")), From, To,
		FUMSLParam::Of(TEXT("tileSize"), Float()).DefaultsTo(32.0),
		FUMSLParam::Of(TEXT("alpha"), Float()).DefaultsTo(1.0),
	} }, [](FMaterialEmitter& Em, FUMSLArguments Args) { return EmitTransform(Em, Args, true); });

	Uses(EUMSLBuiltinUsage::VertexInterpolator);
	Add(TEXT("Interpolate"), { .Params = { FUMSLParam::Any(TEXT("value")) } }, [](FMaterialEmitter& Em, FUMSLArguments Args) { return Em.VertexInterpolator(Args[0]); });
	Add(TEXT("StageSwitch"), { .Params = { FUMSLParam::Any(TEXT("vertexValue")), FUMSLParam::Any(TEXT("pixelValue")) } }, [](FMaterialEmitter& Em, FUMSLArguments Args) { return Em.StageSwitch(Args[0], Args[1]); });

	auto AddEnumValue = [this](const TCHAR* Name, const TCHAR* EnumName, auto EmitValue)
	{
		Table.Add(Name, { .ReturnType = FUMSLType::OfEnum(*FindBuiltinEnum(EnumName)) }, [EmitValue](FMaterialEmitter& Em, FUMSLArguments) -> FValueRef { return Em.ConstantInt(EmitValue(Em)); }, EUMSLFunctionKind::Value);
	};
	AddEnumValue(TEXT("FeatureLevel"), TEXT("EFeatureLevel"), [](FMaterialEmitter& Em) { return static_cast<int32>(Em.GetFeatureLevelToCompile()); });
	AddEnumValue(TEXT("ShadingPath"), TEXT("EShadingPath"), [](FMaterialEmitter& Em) { return static_cast<int32>(Em.GetShadingPathToCompile()); });
	AddEnumValue(TEXT("BindlessConfiguration"), TEXT("EBindlessConfiguration"), [](FMaterialEmitter& Em) { return static_cast<int32>(FShaderPlatformConfig::GetBindlessConfiguration(Em.GetShaderPlatform())); });
	AddValue(TEXT("IsRayTracingSupported"), Bool(), [](FMaterialEmitter& Em) { return Em.ConstantBool(FDataDrivenShaderPlatformInfo::GetSupportsRayTracing(Em.GetShaderPlatform())); });
	Add(TEXT("HasShaderPlatformInfo"), { .ReturnType = Bool(), .Params = { FUMSLParam::OfEnum(TEXT("property"), *FindBuiltinEnum(TEXT("EShaderPlatformInfo"))).Const() } }, [](FMaterialEmitter& Em, FUMSLArguments Args)
	{
		const FString& Name = GetShaderPlatformInfoNames()[*Args[0]->TryGetConstantInteger()];
		return Em.ConstantBool(FGenericDataDrivenShaderPlatformInfo::PropertyToShaderPlatformFunctionMap[Name](Em.GetShaderPlatform()));
	});
	AddValue(TEXT("IsDistanceFieldsEnabled"), Bool(), [](FMaterialEmitter& Em) { return Em.ConstantBool(MaterialTranslation::IsDistanceFieldsEnabled(Em.GetShaderPlatform())); });
	AddValue(TEXT("IsVirtualTexturingEnabled"), Bool(), [](FMaterialEmitter& Em) { return Em.ConstantBool(UseVirtualTexturing(Em.GetShaderPlatform())); });
	AddValue(TEXT("MaxSamplers"), Int(), [](FMaterialEmitter& Em) { return Em.ConstantInt(FDataDrivenShaderPlatformInfo::GetMaxSamplers(Em.GetShaderPlatform())); });
	AddValue(TEXT("IsMaterialExport"), Bool(), [](FMaterialEmitter& Em) { return Em.ConstantBool(Em.IsMaterialExport()); });
	AddValue(TEXT("IsLightmassExport"), Bool(), [](FMaterialEmitter& Em) { return Em.ConstantBool(Em.IsLightmassExport()); });

	AddValue(TEXT("DistanceCullFade"), Float(), [](FMaterialEmitter& Em) { return Em.DistanceCullFade(); });
	AddValue(TEXT("IsPreviousFrame"), Bool(), [](FMaterialEmitter& Em) { return Em.IsPreviousFrame(); });
	AddValue(TEXT("IsRayTracingQuality"), Bool(), [](FMaterialEmitter& Em) { return Em.IsRayTracingQuality(); });
	AddValue(TEXT("IsPathTracingQuality"), Bool(), [](FMaterialEmitter& Em) { return Em.IsPathTracingQuality(); });
	Table.Add(TEXT("PathTracingRayType"), { .ReturnType = FUMSLType::OfEnum(*FindBuiltinEnum(TEXT("EPathTracingRay"))) }, [](FMaterialEmitter& Em, FUMSLArguments) -> FValueRef
	{
		// The later ray types take precedence, like in the Path Tracing Ray Type Switch expression.
		using EPathTracingRayType = FMaterialEmitter::EPathTracingRayType;
		FValueRef RayType = Em.ConstantInt(static_cast<int32>(EPathTracingRayType::Main));
		for (const EPathTracingRayType Type : { EPathTracingRayType::Shadow, EPathTracingRayType::IndirectDiffuse, EPathTracingRayType::IndirectSpecular, EPathTracingRayType::IndirectVolume })
		{
			RayType = Em.Branch(Em.IsPathTracingRayType(Type), Em.ConstantInt(static_cast<int32>(Type)), RayType);
		}
		return RayType;
	}, EUMSLFunctionKind::Value);

	Add(TEXT("DynamicParameter"), { .ReturnType = Float4(), .Params = {
		FUMSLParam::Of(TEXT("index"), Int()).Const(),
		FUMSLParam::Of(TEXT("default"), Float4()).Const().DefaultsWith([](FMaterialEmitter& Em, FUMSLArguments) { return Em.ConstantFloat4(FVector4f(1.0f, 1.0f, 1.0f, 1.0f)); }, TEXT("float4(1, 1, 1, 1)")) } },
		[](FMaterialEmitter& Em, FUMSLArguments Args)
	{
		FVector4f Default;
		for (int32 Component = 0; Component < 4; ++Component)
		{
			Default[Component] = *Em.Subscript(Args[1], Component)->TryGetConstantFloat();
		}
		return Em.DynamicParameter(static_cast<int32>(*Args[0]->TryGetConstantInteger()), Default);
	});

	const FUMSLParam WorldPosition = FUMSLParam::Of(TEXT("position"), Double3()).DefaultsToValue(TEXT("UE::Position()"));
	Add(TEXT("DistanceToNearestSurface"), { .ReturnType = Float(), .Params = { WorldPosition } }, [](FMaterialEmitter& Em, FUMSLArguments Args) { return MaterialTranslation::EmitDistanceToNearestSurface(Em, Args[0]); });
	Add(TEXT("DistanceFieldGradient"), { .ReturnType = Float3(), .Params = { WorldPosition } }, [](FMaterialEmitter& Em, FUMSLArguments Args) { return MaterialTranslation::EmitDistanceFieldGradient(Em, Args[0]); });
	Add(TEXT("DistanceFieldApproxAO"), { .ReturnType = Float(), .Params = {
		WorldPosition,
		FUMSLParam::Of(TEXT("normal"), Float3()).Optional(),
		FUMSLParam::Of(TEXT("baseDistance"), Float()).DefaultsTo(15.0),
		FUMSLParam::Of(TEXT("radius"), Float()).DefaultsTo(150.0),
		FUMSLParam::Of(TEXT("numSteps"), Int()).Const().DefaultsTo(1),
		FUMSLParam::Of(TEXT("stepScale"), Float()).Const().DefaultsTo(3.0) } },
		[](FMaterialEmitter& Em, FUMSLArguments Args)
	{
		// Clamped before the unsigned conversion, so a negative count doesn't wrap to the maximum.
		const uint32 NumSteps = static_cast<uint32>(FMath::Clamp<MIR::TInteger>(*Args[4]->TryGetConstantInteger(), 1, MAX_uint32));
		return MaterialTranslation::EmitDistanceFieldApproxAO(Em, Args[0], Args[1], Args[2], Args[3], NumSteps, *Args[5]->TryGetConstantFloat());
	});

	const FUMSLParam ZeroFloat2Seed = FUMSLParam::Of(TEXT("seed"), Float2()).DefaultsWith([](FMaterialEmitter& Em, FUMSLArguments) { return Em.ConstantFloat2({ 0.0f, 0.0f }); }, TEXT("float2(0, 0)"));
	Add(TEXT("Sobol"), { .ReturnType = Float2(), .Params = {
		FUMSLParam::Of(TEXT("cell"), Float2()).DefaultsWith([](FMaterialEmitter& Em, FUMSLArguments) { return Em.ConstantFloat2({ 0.0f, 0.0f }); }, TEXT("float2(0, 0)")),
		FUMSLParam::Of(TEXT("index"), Int()).DefaultsTo(0),
		ZeroFloat2Seed } },
		[](FMaterialEmitter& Em, FUMSLArguments Args) { return MaterialTranslation::EmitSobol(Em, Args[0], Args[1], Args[2]); });
	Add(TEXT("TemporalSobol"), { .ReturnType = Float2(), .Params = { FUMSLParam::Of(TEXT("index"), Int()).DefaultsTo(0), ZeroFloat2Seed } },
		[](FMaterialEmitter& Em, FUMSLArguments Args) { return MaterialTranslation::EmitTemporalSobol(Em, Args[0], Args[1]); });

	Add(TEXT("SRGBColorToWorkingColorSpace"), { .Params = { FUMSLParam::Any(TEXT("color")) } }, [](FMaterialEmitter& Em, FUMSLArguments Args) { return Em.SRGBColorToWorkingColorSpace(Args[0]); });

	Add(TEXT("ShadingModel"), { .ReturnType = Int(), .Params = { FUMSLParam::OfEnum(TEXT("model"), *FindBuiltinEnum(TEXT("EShadingModel"))).Const() } },
		[](FMaterialEmitter& Em, FUMSLArguments Args) { return Em.ShadingModel(static_cast<EMaterialShadingModel>(*Args[0]->TryGetConstantInteger())); });

	Add(TEXT("HairAttributes"), { .ReturnType = FUMSLType{ MIR::FType::MakeAggregate(MaterialTranslation::GetHairAttributesAggregate()) }, .Params = {
		FUMSLParam::Of(TEXT("tangentSpace"), Bool()).Const().DefaultsWith([](FMaterialEmitter& Em, FUMSLArguments) { return Em.ConstantBool(false); }, TEXT("false")) } },
		[](FMaterialEmitter& Em, FUMSLArguments Args) { return Em.HairAttributes(*Args[0]->TryGetConstantBool()); });
	Add(TEXT("HairColor"), { .ReturnType = Float3(), .Params = {
		FUMSLParam::Of(TEXT("melanin"), Float()).DefaultsTo(0.5),
		FUMSLParam::Of(TEXT("redness"), Float()).DefaultsTo(0.0),
		FUMSLParam::Of(TEXT("dyeColor"), Float3()).DefaultsWith([](FMaterialEmitter& Em, FUMSLArguments) { return Em.ConstantFloat3({ 1.0f, 1.0f, 1.0f }); }, TEXT("float3(1, 1, 1)")) } },
		[](FMaterialEmitter& Em, FUMSLArguments Args) { return Em.HairColor(Args[0], Args[1], Args[2]); });

	const FUMSLParam PhysicsFieldTarget = FUMSLParam::OfEnum(TEXT("target"), *FindBuiltinEnum(TEXT("EPhysicsField"))).Const();
	auto EmitPhysicsField = [](bool bSample)
	{
		return [bSample](FMaterialEmitter& Em, FUMSLArguments Args) -> FValueRef
		{
			// The value of a target is its output type and its index (see EPhysicsField).
			const int32 Target = static_cast<int32>(*Args[0]->TryGetConstantInteger());
			const int32 Index = Target & 0xff;
			switch (static_cast<EFieldOutputType>(Target >> 8))
			{
				case Field_Output_Vector: return MaterialTranslation::EmitPhysicsField(Em, Args[1], static_cast<EFieldVectorType>(Index), bSample);
				case Field_Output_Scalar: return MaterialTranslation::EmitPhysicsField(Em, Args[1], static_cast<EFieldScalarType>(Index), bSample);
				default:                  return MaterialTranslation::EmitPhysicsField(Em, Args[1], static_cast<EFieldIntegerType>(Index), bSample);
			}
		};
	};
	Add(TEXT("SamplePhysicsField"), { .Params = { PhysicsFieldTarget, WorldPosition } }, EmitPhysicsField(true));
	Add(TEXT("EvalPhysicsField"), { .Params = { PhysicsFieldTarget, WorldPosition } }, EmitPhysicsField(false));

	Add(TEXT("SpeedTree"), { .ReturnType = Float3(), .Params = {
		FUMSLParam::OfEnum(TEXT("geometry"), *FindBuiltinEnum(TEXT("ESpeedTreeGeometry"))).DefaultsTo(STG_Branch),
		FUMSLParam::OfEnum(TEXT("wind"), *FindBuiltinEnum(TEXT("ESpeedTreeWind"))).DefaultsTo(STW_None),
		FUMSLParam::OfEnum(TEXT("lod"), *FindBuiltinEnum(TEXT("ESpeedTreeLOD"))).DefaultsTo(STLOD_Pop),
		FUMSLParam::Of(TEXT("billboardThreshold"), Float()).Const().DefaultsTo(0.9),
		FUMSLParam::Of(TEXT("extraBend"), Float3()).Optional(),
		FUMSLParam::Of(TEXT("accurateWindVelocities"), Bool()).Const().DefaultsWith([](FMaterialEmitter& Em, FUMSLArguments) { return Em.ConstantBool(false); }, TEXT("false")) } },
		[](FMaterialEmitter& Em, FUMSLArguments Args)
	{
		return Em.SpeedTree(Args[0], Args[1], Args[2], *Args[3]->TryGetConstantFloat(), Args[4].IsValid(), Args[4], *Args[5]->TryGetConstantBool());
	});

	Add(TEXT("PostVolumeUserFlagTest"), { .ReturnType = Float(), .Params = { FUMSLParam::Of(TEXT("bitIndex"), Int()) } }, [](FMaterialEmitter& Em, FUMSLArguments Args) { return Em.PostVolumeUserFlagTest(Args[0]); });

	Add(TEXT("MapARPassthroughCameraUV"), { .ReturnType = Float2(), .Params = { FUMSLParam::Of(TEXT("uv"), Float2()) } }, [](FMaterialEmitter& Em, FUMSLArguments Args) { return Em.MapARPassthroughCameraUV(Args[0]); });

	const FUMSLParam SceneUV = FUMSLParam::Of(TEXT("uv"), Float2()).Optional();
	const FUMSLParam SceneUVMode = FUMSLParam::OfEnum(TEXT("mode"), *FindBuiltinEnum(TEXT("ESceneUV"))).Const().DefaultsTo(0);
	auto IsOffsetFraction = [](FValueRef Mode) { return *Mode->TryGetConstantInteger() == 1; };
	const FUMSLType SceneTextureType{ MaterialTranslation::GetSceneTextureType() };
	Add(TEXT("SceneTexture"), { .ReturnType = SceneTextureType, .Params = { FUMSLParam::OfEnum(TEXT("id"), *FindBuiltinEnum(TEXT("ESceneTexture"))).Const() } },
		[](FMaterialEmitter& Em, FUMSLArguments Args) { return MaterialTranslation::EmitSceneTexture(Em, static_cast<ESceneTextureId>(*Args[0]->TryGetConstantInteger())); });
	Add(TEXT("UserSceneTexture"), { .ReturnType = SceneTextureType, .Params = { FUMSLParam::Of(TEXT("name"), FUMSLType::String()).Const() } },
		[](FMaterialEmitter& Em, FUMSLArguments Args) -> FValueRef
	{
		const FString Name(*Args[0]->TryGetConstantString());
		if (Name.TrimStartAndEnd().IsEmpty())
		{
			return Em.Error(TEXT("A user scene texture has a name, e.g. UE::UserSceneTexture(\"Blurred\")."));
		}
		return MaterialTranslation::EmitUserSceneTexture(Em, FName(*Name));
	});
	Uses(EUMSLBuiltinUsage::SceneColor);
	Add(TEXT("SceneColor"), { .ReturnType = Float4(), .Params = { SceneUV, SceneUVMode } },
		[IsOffsetFraction](FMaterialEmitter& Em, FUMSLArguments Args) { return MaterialTranslation::EmitSceneColorSample(Em, Args[0], IsOffsetFraction(Args[1])); });
	Add(TEXT("SceneDepth"), { .ReturnType = Float(), .Params = { SceneUV, SceneUVMode } },
		[IsOffsetFraction](FMaterialEmitter& Em, FUMSLArguments Args) { return MaterialTranslation::EmitSceneDepthSample(Em, Args[0], IsOffsetFraction(Args[1])); });
	Add(TEXT("SceneDepthWithoutWater"), { .ReturnType = Float(), .Params = { SceneUV, FUMSLParam::Of(TEXT("fallback"), Float()).DefaultsTo(1000000.0), SceneUVMode } },
		[IsOffsetFraction](FMaterialEmitter& Em, FUMSLArguments Args) { return MaterialTranslation::EmitSceneDepthWithoutWaterSample(Em, Args[0], IsOffsetFraction(Args[2]), Args[1]); });
	Add(TEXT("DBufferTexture"), { .ReturnType = Float4(), .Params = { FUMSLParam::OfEnum(TEXT("id"), *FindBuiltinEnum(TEXT("EDBufferTexture"))).Const(), SceneUV } },
		[](FMaterialEmitter& Em, FUMSLArguments Args) { return MaterialTranslation::EmitDBufferTextureSample(Em, static_cast<EDBufferTextureId>(*Args[0]->TryGetConstantInteger()), Args[1]); });
	Add(TEXT("PathTracingBuffer"), { .ReturnType = Float4(), .Params = { FUMSLParam::OfEnum(TEXT("id"), *FindBuiltinEnum(TEXT("EPathTracingBuffer"))).Const(), SceneUV } },
		[](FMaterialEmitter& Em, FUMSLArguments Args) { return MaterialTranslation::EmitPathTracingBufferTextureSample(Em, static_cast<EPathTracingBufferTextureId>(*Args[0]->TryGetConstantInteger()), Args[1]); });

	using EMaterialCacheSource = MaterialTranslation::EMaterialCacheSource;
	const FUMSLType MaterialCacheSourceType{ MIR::FType::MakeAggregate(MaterialTranslation::GetMaterialCacheSourceAggregate()) };
	Add(TEXT("CachePrimitive"), { .ReturnType = MaterialCacheSourceType, .Params = { FUMSLParam::Of(TEXT("id"), Int()) } },
		[](FMaterialEmitter& Em, FUMSLArguments Args) { return MaterialTranslation::EmitMaterialCacheSource(Em, EMaterialCacheSource::Primitive, Args[0]); });
	Add(TEXT("CacheTagOffset"), { .ReturnType = MaterialCacheSourceType, .Params = { FUMSLParam::Of(TEXT("offset"), Int()) } },
		[](FMaterialEmitter& Em, FUMSLArguments Args) { return MaterialTranslation::EmitMaterialCacheSource(Em, EMaterialCacheSource::TagOffset, Args[0]); });
	Table.Add(TEXT("CacheGlobalField"), { .ReturnType = MaterialCacheSourceType }, [](FMaterialEmitter& Em, FUMSLArguments) -> FValueRef { return MaterialTranslation::EmitMaterialCacheSource(Em, EMaterialCacheSource::GlobalField); }, EUMSLFunctionKind::Value);

	Add(TEXT("Noise"), { .ReturnType = Float(), .Params = {
		WorldPosition,
		FUMSLParam::Of(TEXT("options"), FUMSLType{ MIR::FType::MakeAggregate(MaterialTranslation::GetNoiseOptionsAggregate()) }).Const().DefaultsWith([](FMaterialEmitter& Em, FUMSLArguments) { return Em.Aggregate(MaterialTranslation::GetNoiseOptionsAggregate()); }, TEXT("{}")),
		FUMSLParam::Of(TEXT("filterWidth"), Float()).DefaultsTo(0.0) } },
		[](FMaterialEmitter& Em, FUMSLArguments Args) { return MaterialTranslation::EmitNoise(Em, Args[0], Args[2], Args[1]); });

	// The vector noises, one per function of the Vector Noise expression, which tile every tileSize units if tiling.
	const TArray<FUMSLParam> VectorNoiseParams =
	{
		WorldPosition,
		FUMSLParam::Of(TEXT("quality"), Int()).Const().DefaultsTo(1),
		FUMSLParam::Of(TEXT("tiling"), Bool()).Const().DefaultsWith([](FMaterialEmitter& Em, FUMSLArguments) { return Em.ConstantBool(false); }, TEXT("false")),
		FUMSLParam::Of(TEXT("tileSize"), Float()).Const().DefaultsTo(300.0),
	};
	auto AddVectorNoise = [&Add, &VectorNoiseParams](const TCHAR* Name, EVectorNoiseFunction Function, FUMSLType ReturnType)
	{
		Add(Name, { .ReturnType = ReturnType, .Params = VectorNoiseParams }, [Function](FMaterialEmitter& Em, FUMSLArguments Args)
		{
			return MaterialTranslation::EmitVectorNoise(Em, Args[0], Function, static_cast<int32>(*Args[1]->TryGetConstantInteger()), *Args[2]->TryGetConstantBool(), *Args[3]->TryGetConstantFloat());
		});
	};
	AddVectorNoise(TEXT("CellNoise"), VNF_CellnoiseALU, Float3());
	AddVectorNoise(TEXT("PerlinNoise3D"), VNF_VectorALU, Float3());
	AddVectorNoise(TEXT("PerlinGradientNoise"), VNF_GradientALU, Float4());
	AddVectorNoise(TEXT("PerlinCurlNoise"), VNF_CurlALU, Float3());
	AddVectorNoise(TEXT("VoronoiNoise"), VNF_VoronoiALU, Float4());

	NumBuiltins = Table.Functions.Num();
	AddExterns();

	// The functions are declared once all are registered, as they move until then.
	for (int32 Index = 0; Index < Table.Functions.Num(); ++Index)
	{
		AddSymbol<FFunctionSymbol>(Index < NumIntrinsics ? GlobalScope : Engine->MemberScope, Table.Functions[Index], Index < NumBuiltins ? EFunctionOrigin::Builtin : EFunctionOrigin::Extern);
	}

	for (FPendingDefault* const Pending : PendingDefaults)
	{
		Pending->Function = FindDefault(Pending->Spelling).Function;
	}
}

// The type the code reads an external declaration returning Type as; any, spelled auto, for a type the code can't spell,
// e.g. a matrix.
static FUMSLType GetExternType(EMaterialValueType Type)
{
	switch (Type)
	{
		case MCT_Bool:             return MIR::FType::MakeBoolScalar();
		case MCT_Float:
		case MCT_Float1:           return MIR::FType::MakeFloatScalar();
		case MCT_Float2:           return MIR::FType::MakeFloatVector(2);
		case MCT_Float3:           return MIR::FType::MakeFloatVector(3);
		case MCT_Float4:           return MIR::FType::MakeFloatVector(4);
		case MCT_UInt1:            return MIR::FType::MakeIntScalar();
		case MCT_UInt2:            return MIR::FType::MakeIntVector(2);
		case MCT_UInt3:            return MIR::FType::MakeIntVector(3);
		case MCT_UInt4:            return MIR::FType::MakeIntVector(4);
		case MCT_LWCScalar:        return MIR::FType::MakeScalar(MIR::EScalarKind::Double);
		case MCT_LWCVector2:       return MIR::FType::MakeVector(MIR::EScalarKind::Double, 2);
		case MCT_LWCVector3:       return MIR::FType::MakeVector(MIR::EScalarKind::Double, 3);
		case MCT_LWCVector4:       return MIR::FType::MakeVector(MIR::EScalarKind::Double, 4);
		case MCT_TextureMeshPaint: return MaterialTranslation::GetMeshPaintVirtualTextureType();
		default:                   return {};
	}
}

// What the material tracks of the externs, like of the expressions dedicated to them (see FUMSLFunction::Usage).
static EUMSLBuiltinUsage GetExternUsage(FStringView Name)
{
	static const TPair<const TCHAR*, EUMSLBuiltinUsage> Usages[] =
	{
		{ TEXT("GetPerInstanceRandom"),            EUMSLBuiltinUsage::PerInstanceRandom },
		{ TEXT("GetPerInstanceCustomData"),        EUMSLBuiltinUsage::PerInstanceCustomData },
		{ TEXT("GetPerInstanceCustomData3Vector"), EUMSLBuiltinUsage::PerInstanceCustomData },
	};
	for (const TPair<const TCHAR*, EUMSLBuiltinUsage>& Usage : Usages)
	{
		if (Name.Equals(Usage.Key, ESearchCase::CaseSensitive))
		{
			return Usage.Value;
		}
	}
	return EUMSLBuiltinUsage::None;
}

void FUMSLBuiltins::AddExterns()
{
	// Arguments are of any type, spelled argN.
	for (const MaterialTranslation::FBuiltinDeclarationInfo& Declaration : MaterialTranslation::GetBuiltinDeclarations())
	{
		const FStringView Name = Owned.NewString(Declaration.Name.ToString());
		if (Table.Functions.ContainsByPredicate([&Name](const FUMSLFunction& Function) { return Function.Name.Equals(Name, ESearchCase::CaseSensitive); }))
		{
			continue;
		}

		FUMSLFunctionSignature Signature{ .ReturnType = GetExternType(Declaration.ReturnType) };
		for (int32 Index = 0; Index < Declaration.NumArguments; ++Index)
		{
			Signature.Params.Add(FUMSLParam::Any(Owned.NewString(WriteToString<16>(TEXT("arg"), Index))));
		}
		const EUMSLFunctionKind Kind = Declaration.NumArguments > 0 ? EUMSLFunctionKind::Function : EUMSLFunctionKind::Value;
		Table.NextUsage = GetExternUsage(Name);
		Table.Add(Name, MoveTemp(Signature), [ExternName = Declaration.Name](FMaterialEmitter& Em, FUMSLArguments Args) -> FValueRef
		{
			return Em.Builtin(ExternName, Args);
		}, Kind);
	}
}

// Emits the call of Function, which takes no argument, with its defaults: the default of a parameter naming it (see
// FUMSLParam::DefaultsToValue).
FValueRef EmitWithDefaults(FMaterialEmitter& Em, const FUMSLFunction& Function)
{
	const TConstArrayView<FUMSLParam> Params = Function.Signature->Params;
	MIR::TTemporaryArray<FValueRef> Defaults(Params.Num());
	for (int32 Index = 0; Index < Params.Num(); ++Index)
	{
		const FUMSLParam& Param = Params[Index];
		const FValueRef Default = Param.Default(Em, Defaults.Left(Index));
		Defaults[Index] = Default && !Param.Type.IsAny() ? Em.Cast(Default, Param.Type.MIRType) : Default;
	}
	return Function.Emit(Em, Defaults);
}

} // namespace UE::UMSL::Private

#endif // WITH_EDITOR
