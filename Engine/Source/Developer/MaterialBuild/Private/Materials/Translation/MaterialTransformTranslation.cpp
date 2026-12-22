// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/Translation/MaterialEmitter.h"

#if WITH_EDITOR

#include "Materials/Translation/MaterialCompatibility.h"
#include "MIR/MIRExtern.h"

static bool IsConstFloatOfPow2Expression(MIR::FValueRef TileScaleIndexValue)
{
	using namespace MaterialTranslation;
	if (MIR::FConstant* ConstIndex = TileScaleIndexValue->As<MIR::FConstant>())
	{
		return IsFloatPowerOfTwo(ConstIndex->Float);
	}
	else if (MIR::FComposite* Composite = TileScaleIndexValue->As<MIR::FComposite>())
	{
		for (MIR::FValue* Component : Composite->GetComponents())
		{
			MIR::FConstant* ConstComponent = Component->As<MIR::FConstant>();
			if (!ConstComponent || !IsFloatPowerOfTwo(ConstComponent->Float))
			{
				return false;
			}
		}
		return true;
	}
	return false;
}

static MIR::FValueRef EmitPeriodicWorldPositionOrigin(FMaterialEmitter& Em, MIR::FValueRef TileScaleIndexValue)
{
	return Em.Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float3, IsConstFloatOfPow2Expression(TileScaleIndexValue) ? TEXT("GetPeriodicWorldOrigin_Pow2($0)") : TEXT("GetPeriodicWorldOrigin($0)") }, TileScaleIndexValue);
}

static MIR::FValueRef EmitMatrixCastTo3x3(FMaterialEmitter& Em, MIR::FValueRef MatrixValue)
{
	return Em.Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float3x3, MatrixValue->Type.IsDouble() ? TEXT("DFToFloat3x3($0)") : TEXT("(float3x3)$0") }, MatrixValue);
}

static MIR::FValueRef EmitMatrixMultiply(FMaterialEmitter& Em, MIR::FValueRef VectorValue, MIR::FValueRef MatrixValue, bool bHasWComponent)
{
	if (bHasWComponent)
	{
		// mul(Float4(V, 1.0), M).xyz
		MIR::FValueRef const Vector4Value = Em.Vector4(VectorValue, Em.ConstantOne(MIR::EScalarKind::Float));
		return Em.Swizzle(Em.MatrixMultiply(Vector4Value, MatrixValue), MIR::FSwizzleMask::XYZ());
	}
	return Em.MatrixMultiply(VectorValue, EmitMatrixCastTo3x3(Em, MatrixValue)); // mul(V, (Float3x3)M)
}

static MIR::FValueRef EmitMultiplyTransposeMatrix(FMaterialEmitter& Em, MIR::FValueRef MatrixValue, MIR::FValueRef VectorValue, bool bHasWComponent)
{
	// TODO: this should be removed when the Transpose operator is added to the translator.
	if (bHasWComponent)
	{
		// mul(M, Float4(V, 1.0)).xyz
		MIR::FValueRef const Vector4Value = Em.Vector4(VectorValue, Em.ConstantOne(MIR::EScalarKind::Float));
		return Em.Swizzle(Em.MatrixMultiply(MatrixValue, Vector4Value), MIR::FSwizzleMask::XYZ());
	}
	return Em.MatrixMultiply(EmitMatrixCastTo3x3(Em, MatrixValue), VectorValue); // mul((Float3x3)M, V)
}

static MIR::FValueRef EmitMultiplyTranslatedMatrix(FMaterialEmitter& Em, MIR::FValueRef VectorValue, MIR::FValueRef MatrixPreTranslation, bool bHasWComponent)
{
	if (bHasWComponent)
	{
		// mul(Float4(V, 1.0), DFFastToTranslatedWorld(M, ResolvedView.PreViewTranslation)).xyz
		MatrixPreTranslation = Em.Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float4x4, TEXT("DFFastToTranslatedWorld($0, ResolvedView.<PREV>PreViewTranslation)") }, MatrixPreTranslation);
		MIR::FValueRef const Vector4Value = Em.Vector4(VectorValue, Em.ConstantOne(MIR::EScalarKind::Float));
		return Em.Swizzle(Em.MatrixMultiply(Vector4Value, MatrixPreTranslation), MIR::FSwizzleMask::XYZ());
	}
	else
	{
		// mul(V, DFToFloat3x3(M))
		return Em.MatrixMultiply(VectorValue, EmitMatrixCastTo3x3(Em, MatrixPreTranslation));
	}
}

static MIR::FValueRef EmitMultiplyLWCMatrix(FMaterialEmitter& Em, MIR::FValueRef VectorValue, MIR::FValueRef MatrixValue, bool bHasWComponent, bool bDemote)
{
	static const FMaterialEmitter::FExternInlineDeclaration DeclA{ .Type = MIR::FType::MakeFloatVector(3), .Flags = MIR::EExternFlags::Inline | MIR::EExternFlags::ZeroDifferentials | MIR::EExternFlags::Pure, .CodeHLSL = TEXT("WSMultiplyDemote($0, $1)") };
	static const FMaterialEmitter::FExternInlineDeclaration DeclB{ .Type = MIR::FType::MakeDoubleVector(3), .Flags = MIR::EExternFlags::Inline | MIR::EExternFlags::ZeroDifferentials | MIR::EExternFlags::Pure, .CodeHLSL = TEXT("WSMultiply($0, $1)") };
	static const FMaterialEmitter::FExternInlineDeclaration DeclC{ .Type = MIR::FType::MakeFloatVector(3), .Flags = MIR::EExternFlags::Inline | MIR::EExternFlags::ZeroDifferentials | MIR::EExternFlags::Pure, .CodeHLSL = TEXT("WSMultiplyVector($0, $1)") };

	const FMaterialEmitter::FExternInlineDeclaration& Decl = bHasWComponent ? ( bDemote ? DeclA : DeclB ) : DeclC;
	const bool bRequiresVectorDouble = (bHasWComponent && bDemote);

	if (VectorValue->Type.IsDouble() != bRequiresVectorDouble)
	{
		VectorValue = Em.CastToScalarKind(VectorValue, bRequiresVectorDouble ? MIR::EScalarKind::Double : MIR::EScalarKind::Float);
	}

	return Em.Extern<FMaterialEmitter::FExternFromInlineDecl>(&Decl, VectorValue, MatrixValue);
}

static MIR::FValueRef TransformBetweenBases(FMaterialEmitter& Em, MIR::FValueRef InputValue, EMaterialCommonBasis TransformSourceBasis, EMaterialCommonBasis TransformDestBasis,
	bool bIsPositionTransform, MIR::FValueRef PeriodicWorldTileSizeValue, MIR::FValueRef FirstPersonInterpolationAlphaValue)
{
	// Lightmass has no transforms and passes the input through untouched, like the legacy translator.
	if (Em.IsLightmassExport())
	{
		return InputValue;
	}

	// Construct float3(0,0,x) out of the input if it is a scalar
	// This way artists can plug in a scalar and it will be treated as height, or a vector displacement
	if (TransformSourceBasis == MCB_Tangent && InputValue->Type.IsScalar())
	{
		MIR::FValueRef Zero = Em.ConstantZero(MIR::EScalarKind::Float);
		InputValue = Em.Vector3(Zero, Zero, InputValue);
	}
	
	// Cast the input value to a 3 component vector then make sure it's valid.
	InputValue = Em.CastToVector(InputValue, 3);
	if (!InputValue.IsValid())
	{
		return InputValue.To(Em.GetInvalid());
	}

	// Only world space position transforms keep LWC precision. 
	// Every other basis is single-precision, so demote LWC inputs to float before the transform.
	const bool bKeepLWC = (TransformSourceBasis == MCB_World && bIsPositionTransform);
	InputValue = Em.CastToScalarKind(InputValue, bKeepLWC ? MIR::EScalarKind::Double : MIR::EScalarKind::Float);
	if (!InputValue.IsValid())
	{
		return InputValue.To(Em.GetInvalid());
	}

	if (TransformSourceBasis == TransformDestBasis)
	{
		return InputValue;
	}

	MIR::FType ResultType = (TransformDestBasis == MCB_World && bIsPositionTransform) ? MIR::FType::MakeDoubleVector(3) : MIR::FType::MakeFloatVector(3);

	EMaterialCommonBasis IntermediaryBasis = MCB_World;

	switch (TransformSourceBasis)
	{
		case MCB_Tangent:
			check(!bIsPositionTransform);
			if (TransformDestBasis == MCB_World)
			{
				return Em.MatrixMultiply(InputValue, Em.Builtin(MaterialBuiltins::TangentToWorld));
			}
			// else use MCB_World as intermediary basis
			break;

		case MCB_Local:
			switch (TransformDestBasis)
			{
				case MCB_World:
				{
					return Em.Extern<MIR::FExternSimpleHLSL>(
						{
							bIsPositionTransform ? MIR::EExternSimpleType::Double3 : MIR::EExternSimpleType::Float3,
							bIsPositionTransform ? TEXT("TransformLocalPositionTo<PREV>World(Parameters, $0)") : TEXT("TransformLocalVectorTo<PREV>World(Parameters, $0)")
						}, InputValue);
				}

				case MCB_TranslatedWorld:
					if (bIsPositionTransform)
					{
						return EmitMultiplyTranslatedMatrix(Em, InputValue, Em.Builtin(MaterialBuiltins::LocalToWorldDF), bIsPositionTransform);
					}
					break;

				case MCB_PeriodicWorld:
				case MCB_FirstPerson:
					IntermediaryBasis = MCB_TranslatedWorld;
					break;

				default:
					// else use MCB_World as intermediary basis
					break;
			}
			break;

		case MCB_TranslatedWorld:
			switch (TransformDestBasis)
			{
				case MCB_World:
					// Use Negate then Add to avoid Subtract behavior which assumes we want a relative offset demotes to float.
					return bIsPositionTransform
						? Em.Add(Em.Negate(Em.Builtin(MaterialBuiltins::PreViewTranslation)), InputValue)
						: InputValue;

				case MCB_Camera:
					return EmitMatrixMultiply(Em, InputValue, Em.Builtin(MaterialBuiltins::TranslatedWorldToCameraView), bIsPositionTransform);

				case MCB_View:
					return EmitMatrixMultiply(Em, InputValue, Em.Builtin(MaterialBuiltins::TranslatedWorldToView), bIsPositionTransform);

				case MCB_Tangent:
					return EmitMultiplyTransposeMatrix(Em, Em.Builtin(MaterialBuiltins::TangentToWorld), InputValue, bIsPositionTransform);

				case MCB_Local:
					return EmitMultiplyTranslatedMatrix(Em, InputValue, Em.Builtin(MaterialBuiltins::WorldToLocalDF), bIsPositionTransform);

				case MCB_MeshParticle:
					return EmitMultiplyTranslatedMatrix(Em, InputValue, Em.Builtin(MaterialBuiltins::WorldToParticle), bIsPositionTransform);

				case MCB_Instance:
					return EmitMultiplyTranslatedMatrix(Em, InputValue, Em.Builtin(MaterialBuiltins::WorldToInstanceDF), bIsPositionTransform);

				case MCB_PeriodicWorld:
					if (!PeriodicWorldTileSizeValue.IsValid())
					{
						return Em.Error(TEXT("Missing periodic world tile size"));
					}
					return Em.Subtract(InputValue, EmitPeriodicWorldPositionOrigin(Em, PeriodicWorldTileSizeValue));

				case MCB_FirstPerson:
				{
					if (!FirstPersonInterpolationAlphaValue.IsValid())
					{
						return Em.Error(TEXT("Missing first person interpolation alpha"));
					}
					// The first person transform is actually a 3x3 matrix and can therefore be used for derivatives as well.
					MIR::FValueRef LerpAlphaClampedIndexValue = Em.Saturate(Em.CastToFloat(FirstPersonInterpolationAlphaValue, 1));
					return Em.Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float3, TEXT("TransformTo<PREVIOUS>FirstPerson($0, $1)") }, InputValue, LerpAlphaClampedIndexValue);
				}

				default:
					break; // else use MCB_World as intermediary basis
			}
			break;

		case MCB_World:
			switch (TransformDestBasis)
			{
				case MCB_Tangent:
					return EmitMultiplyTransposeMatrix(Em, Em.Builtin(MaterialBuiltins::TangentToWorld), InputValue, bIsPositionTransform);

				case MCB_Local:
					return EmitMultiplyLWCMatrix(Em, InputValue, Em.Builtin(MaterialBuiltins::WorldToLocal), bIsPositionTransform, true);

				case MCB_TranslatedWorld:
					return bIsPositionTransform
						? Em.Add(InputValue, Em.Builtin(MaterialBuiltins::PreViewTranslation))
						: InputValue;

				case MCB_MeshParticle:
					return EmitMultiplyLWCMatrix(Em, InputValue, Em.Builtin(MaterialBuiltins::WorldToParticle), bIsPositionTransform, true);

				case MCB_Instance:
					return EmitMultiplyLWCMatrix(Em, InputValue, Em.Builtin(MaterialBuiltins::WorldToInstance), bIsPositionTransform, true);

				default:
					// else use MCB_TranslatedWorld as intermediary basis
					IntermediaryBasis = MCB_TranslatedWorld;
					break;
			}
			break;

		case MCB_Camera:
			if (TransformDestBasis == MCB_TranslatedWorld)
			{
				return EmitMatrixMultiply(Em, InputValue, Em.Builtin(MaterialBuiltins::CameraViewToTranslatedWorld), bIsPositionTransform);
			}
			
			// else use MCB_TranslatedWorld as intermediary basis
			IntermediaryBasis = MCB_TranslatedWorld;
			break;

		case MCB_View:
			if (TransformDestBasis == MCB_TranslatedWorld)
			{
				return EmitMatrixMultiply(Em, InputValue, Em.Builtin(MaterialBuiltins::ViewToTranslatedWorld), bIsPositionTransform);
			}

			// else use MCB_TranslatedWorld as intermediary basis
			IntermediaryBasis = MCB_TranslatedWorld;
			break;

		case MCB_MeshParticle:
			switch (TransformDestBasis)
			{
				case MCB_World:
					return EmitMultiplyLWCMatrix(Em, InputValue, Em.Builtin(MaterialBuiltins::ParticleToWorld), bIsPositionTransform, false);

				case MCB_TranslatedWorld:
					return EmitMultiplyTranslatedMatrix(Em, InputValue, Em.Builtin(MaterialBuiltins::ParticleToWorld), bIsPositionTransform);

				case MCB_PeriodicWorld:
				case MCB_FirstPerson:
					IntermediaryBasis = MCB_TranslatedWorld;
					break;

				default:
					break; // use World as an intermediary base
			}
			break;

		case MCB_Instance:
			switch(TransformDestBasis)
			{
				case MCB_World:
					return EmitMultiplyLWCMatrix(Em, InputValue, Em.Builtin(MaterialBuiltins::InstanceToWorld), bIsPositionTransform, false);

				case MCB_TranslatedWorld:
					return EmitMultiplyTranslatedMatrix(Em, InputValue, Em.Builtin(MaterialBuiltins::InstanceToWorldDF), bIsPositionTransform);

				case MCB_PeriodicWorld:
				case MCB_FirstPerson:
					IntermediaryBasis = MCB_TranslatedWorld;
					break;

				default:
					break; // use World as an intermediary base
			}
			break;

		case MCB_PeriodicWorld:
			switch (TransformDestBasis)
			{
				case MCB_TranslatedWorld:
					if (!PeriodicWorldTileSizeValue.IsValid())
					{
						return Em.Error(TEXT("Missing periodic world tile size"));
					}
					return Em.Add(InputValue, EmitPeriodicWorldPositionOrigin(Em, PeriodicWorldTileSizeValue));

				default:
					// else use MCB_TranslatedWorld as intermediary basis
					IntermediaryBasis = MCB_TranslatedWorld;
					break;
			}
			break;

		case MCB_FirstPerson:
			UE_MIR_UNREACHABLE(); // MCB_FirstPerson is not supported as a source basis. This should've been caught earlier in validation.

		default:
			UE_MIR_UNREACHABLE();
	}

	// Check intermediary basis so we don't have infinite recursion
	check(IntermediaryBasis != TransformSourceBasis);
	check(IntermediaryBasis != TransformDestBasis);

	// Use intermediary basis
	MIR::FValueRef IntermediaryBasisA = TransformBetweenBases(Em, InputValue, TransformSourceBasis, IntermediaryBasis, bIsPositionTransform, PeriodicWorldTileSizeValue, FirstPersonInterpolationAlphaValue);
	MIR::FValueRef IntermediaryBasisB = TransformBetweenBases(Em, IntermediaryBasisA, IntermediaryBasis, TransformDestBasis, bIsPositionTransform, PeriodicWorldTileSizeValue, FirstPersonInterpolationAlphaValue);

	return IntermediaryBasisB;
}

MIR::FValueRef FMaterialEmitter::TransformVector(MIR::FValueRef InputValue, EMaterialCommonBasis TransformSourceBasis, EMaterialCommonBasis TransformDestBasis, bool bIsPositionTransform, MIR::FValueRef PeriodicWorldTileSizeValue, MIR::FValueRef FirstPersonInterpolationAlphaValue)
{
	if (bIsPositionTransform && (TransformSourceBasis == MCB_Tangent || TransformDestBasis == MCB_Tangent))
	{
		return Error(TEXT("Tangent basis not available for position transformations"));
	}
	if (TransformSourceBasis == MCB_FirstPerson && TransformDestBasis != MCB_FirstPerson)
	{
		return Error(TEXT("Transforming from First Person Space is not supported"));
	}

	MIR::FValueRef OutputValue = TransformBetweenBases(*this, InputValue, TransformSourceBasis, TransformDestBasis, bIsPositionTransform, PeriodicWorldTileSizeValue, FirstPersonInterpolationAlphaValue);
	if (!OutputValue.IsValid() || OutputValue.IsPoison())
	{
		return OutputValue;
	}

	// Only a position in world space keeps large world coordinates.
	if (TransformDestBasis == MCB_World && bIsPositionTransform)
	{
		return OutputValue->Type.IsDouble() ? OutputValue : CastToScalarKind(OutputValue, MIR::EScalarKind::Double);
	}
	return OutputValue->Type.IsDouble() ? CastToFloatKind(OutputValue) : OutputValue;
}

#endif // WITH_EDITOR
