// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "NiagaraStatelessModule_SolveVelocitiesAndForcesWithCollision.h"

#include "Stateless/NiagaraStatelessDrawDebugContext.h"
#include "Stateless/Modules/NiagaraStatelessModuleCommon.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(NiagaraStatelessModule_SolveVelocitiesAndForcesWithCollision)

namespace NSMSolveWithCollisionPrivate
{
	using FModuleType = UNiagaraStatelessModule_SolveVelocitiesAndForcesWithCollision;

	struct FModuleBuiltData
	{
		NiagaraStateless::FPhysicsBuildData		PhysicsData;

		int32									PositionVariableOffset			= INDEX_NONE;
		int32									VelocityVariableOffset			= INDEX_NONE;
		int32									PreviousPositionVariableOffset	= INDEX_NONE;
		int32									PreviousVelocityVariableOffset	= INDEX_NONE;

		uint32									PlaneEnabled = 0u;
		FNiagaraStatelessRangeVector4			Planes[FModuleType::MaxCollisionPlanes];

		float									Restitution = 0.0f;
		float									Friction = 0.0f;
		int32									MaxBounces = 0;
		ENiagaraLightweightMaxBouncesReaction	MaxBouncesReaction = ENiagaraLightweightMaxBouncesReaction::Continue;
		float									RestVelocity = 0.0f;
	};

	static FVector3f IntegrateForces(float Age, float Drag, const FVector3f& Velocity, const FVector3f& Wind, const FVector3f& Acceleration)
	{
		if (Drag > 0.0001f)
		{
			const FVector3f TerminalVelocity = Acceleration / Drag + Wind;
			const FVector3f IntVelocity = Velocity - TerminalVelocity;
			const float LambdaAge = (1.0f - FMath::Exp(-(Age * Drag))) / Drag;
			return IntVelocity * LambdaAge + TerminalVelocity * Age;
		}
		return Age * (Velocity + Wind) + 0.5f * Acceleration * Age * Age;
	}

	static float EarliestPlaneCrossing(float C0, float C1, float C2, float SpanLimit)
	{
		const float NoHit = SpanLimit + 1.0f;
		if (FMath::Abs(C2) < 1.0e-6f)
		{
			if (FMath::Abs(C1) < 1.0e-8f)
			{
				return NoHit;
			}
			const float Root = -C0 / C1;
			return (Root > 1.0e-4f && Root <= SpanLimit) ? Root : NoHit;
		}

		const float Discriminant = C1 * C1 - 4.0f * C2 * C0;
		if (Discriminant < 0.0f)
		{
			return NoHit;
		}

		const float SqrtDiscriminant = FMath::Sqrt(Discriminant);
		const float InvTwoC2 = 0.5f / C2;
		const float RootA = (-C1 - SqrtDiscriminant) * InvTwoC2;
		const float RootB = (-C1 + SqrtDiscriminant) * InvTwoC2;
		const float SmallRoot = FMath::Min(RootA, RootB);
		const float LargeRoot = FMath::Max(RootA, RootB);
		if (SmallRoot > 1.0e-4f && SmallRoot <= SpanLimit)
		{
			return SmallRoot;
		}
		if (LargeRoot > 1.0e-4f && LargeRoot <= SpanLimit)
		{
			return LargeRoot;
		}
		return NoHit;
	}

	static FVector3f IntegrateWithCollision(const FModuleType::FParameters* Parameters, float AgeLimit, const FVector3f& StartPos, const FVector3f& InitialVelocity, const FVector3f& Wind, const FVector3f& Acceleration, float Drag, bool& bExhaustedBounces)
	{
		bExhaustedBounces = false;
		const int32 NumPlanes = Parameters->SolveWithCollision_NumPlanes;
		if (Drag > 0.0001f || NumPlanes <= 0)
		{
			return StartPos + IntegrateForces(AgeLimit, Drag, InitialVelocity, Wind, Acceleration);
		}

		const FPlane4f* const Planes = reinterpret_cast<const FPlane4f*>(&Parameters->SolveWithCollision_Planes[0]);
		const int32 MaxBounces = Parameters->SolveWithCollision_MaxBounces;
		const float Restitution = Parameters->SolveWithCollision_Restitution;
		const float Friction = Parameters->SolveWithCollision_Friction;
		const float RestVelocity = Parameters->SolveWithCollision_RestVelocity;
		const bool bFreezeOnExhaust = Parameters->SolveWithCollision_MaxBouncesReaction != (uint32)ENiagaraLightweightMaxBouncesReaction::Continue;

		FVector3f Position = StartPos;
		FVector3f Velocity = InitialVelocity + Wind;
		float TimeStart = 0.0f;
		bool bLastIterationCollided = false;

		for (int32 Bounce = 0; Bounce < MaxBounces; ++Bounce)
		{
			const float SpanMax = AgeLimit - TimeStart;
			if (SpanMax <= 0.0f)
			{
				bLastIterationCollided = false;
				break;
			}

			float BestSpan = SpanMax + 1.0f;
			int32 BestPlane = INDEX_NONE;
			for (int32 PlaneIndex = 0; PlaneIndex < NumPlanes; ++PlaneIndex)
			{
				const FVector3f& Normal = Planes[PlaneIndex].GetNormal();
				const float C0 = Planes[PlaneIndex].PlaneDot(Position);
				const float C1 = FVector3f::DotProduct(Normal, Velocity);
				const float C2 = 0.5f * FVector3f::DotProduct(Normal, Acceleration);
				const float Span = EarliestPlaneCrossing(C0, C1, C2, SpanMax);
				if (Span <= SpanMax && Span < BestSpan && (C1 + 2.0f * C2 * Span) < 0.0f)
				{
					BestSpan = Span;
					BestPlane = PlaneIndex;
				}
			}

			if (BestPlane == INDEX_NONE)
			{
				bLastIterationCollided = false;
				break;
			}

			Position += Velocity * BestSpan + 0.5f * Acceleration * BestSpan * BestSpan;
			Velocity += Acceleration * BestSpan;

			const FVector3f& Normal = Planes[BestPlane].GetNormal();
			const float NormalVelocity = FVector3f::DotProduct(Velocity, Normal);
			const FVector3f TangentVelocity = Velocity - NormalVelocity * Normal;
			Velocity = TangentVelocity * (1.0f - Friction) - Restitution * NormalVelocity * Normal;

			// Stop bouncing once the rebound is slow and acceleration holds the particle against the plane.
			if (FVector3f::DotProduct(Velocity, Normal) < RestVelocity && FVector3f::DotProduct(Acceleration, Normal) < 0.0f)
			{
				Velocity -= FVector3f::DotProduct(Velocity, Normal) * Normal;
			}

			Position += Normal * 0.01f;
			TimeStart += BestSpan;
			bLastIterationCollided = true;
		}

		// Loop ran to completion while still finding collisions -> we ran out of bounces.
		bExhaustedBounces = bLastIterationCollided;
		if (bExhaustedBounces && bFreezeOnExhaust)
		{
			return Position;
		}

		const float SpanRemaining = FMath::Max(AgeLimit - TimeStart, 0.0f);
		return Position + Velocity * SpanRemaining + 0.5f * Acceleration * SpanRemaining * SpanRemaining;
	}

	static void ParticleSimulate(const NiagaraStateless::FParticleSimulationContext& ParticleSimulationContext)
	{
		const FModuleBuiltData* ModuleBuiltData = ParticleSimulationContext.ReadBuiltData<FModuleBuiltData>();
		const FModuleType::FParameters* Parameters = ParticleSimulationContext.ReadParameterNestedStruct<FModuleType::FParameters>();

		const float* AgeData = ParticleSimulationContext.GetParticleAge();
		const float* PreviousAgeData = ParticleSimulationContext.GetParticlePreviousAge();
		int32* AliveData = ParticleSimulationContext.GetParticleAlive();
		const float InvDeltaTime = ParticleSimulationContext.GetInvDeltaTime();
		const bool bKillOnExhaust = Parameters->SolveWithCollision_MaxBouncesReaction == (uint32)ENiagaraLightweightMaxBouncesReaction::Kill;
		const bool bFreezeOnExhaust = Parameters->SolveWithCollision_MaxBouncesReaction != (uint32)ENiagaraLightweightMaxBouncesReaction::Continue;

		for (uint32 i = 0; i < ParticleSimulationContext.GetNumInstances(); ++i)
		{
			const float Mass = ParticleSimulationContext.RandomScaleBiasFloat(i, 0, Parameters->SolveWithCollision_MassScale, Parameters->SolveWithCollision_MassBias);
			const float Drag = ParticleSimulationContext.RandomScaleBiasFloat(i, 1, Parameters->SolveWithCollision_DragScale, Parameters->SolveWithCollision_DragBias);
			FVector3f InitialVelocity = ParticleSimulationContext.RandomScaleBiasFloat(i, 2, Parameters->SolveWithCollision_VelocityScale, Parameters->SolveWithCollision_VelocityBias);
			const FVector3f Wind = ParticleSimulationContext.RandomScaleBiasFloat(i, 3, Parameters->SolveWithCollision_WindScale, Parameters->SolveWithCollision_WindBias);

			const float MassFactor = 1.0f / FMath::Max(Mass, UE_KINDA_SMALL_NUMBER);
			FVector3f Acceleration = MassFactor * ParticleSimulationContext.RandomScaleBiasFloat(i, 4, Parameters->SolveWithCollision_AccelerationScale, Parameters->SolveWithCollision_AccelerationBias);
			Acceleration += ParticleSimulationContext.RandomScaleBiasFloat(i, 41, Parameters->SolveWithCollision_GravityScale, Parameters->SolveWithCollision_GravityBias);

			const FVector3f StartPosition = ParticleSimulationContext.ReadParticleVariable(ModuleBuiltData->PositionVariableOffset, i, FVector3f::ZeroVector);
			const FVector3f PreviousStartPosition = ParticleSimulationContext.ReadParticleVariable(ModuleBuiltData->PreviousPositionVariableOffset, i, StartPosition);

			if (Parameters->SolveWithCollision_ConeVelocityEnabled != 0)
			{
				const float ConeAngle = ParticleSimulationContext.RandomScaleBiasFloat(i, 5, Parameters->SolveWithCollision_ConeAngleScale, Parameters->SolveWithCollision_ConeAngleBias);
				const float ConeRotation = ParticleSimulationContext.RandomFloat(i, 6) * UE_TWO_PI;
				const FVector2f ScAng = FVector2f(FMath::Sin(ConeAngle), FMath::Cos(ConeAngle));
				const FVector2f ScRot = FVector2f(FMath::Sin(ConeRotation), FMath::Cos(ConeRotation));
				const FVector3f Direction = FVector3f(ScRot.X * ScAng.X, ScRot.Y * ScAng.X, ScAng.Y);

				float VelocityScale = ParticleSimulationContext.RandomScaleBiasFloat(i, 7, Parameters->SolveWithCollision_ConeVelocityScale, Parameters->SolveWithCollision_ConeVelocityBias);
				if (Parameters->SolveWithCollision_ConeVelocityFalloff > 0.0f)
				{
					const float Falloff = FMath::Pow(FMath::Clamp(ScAng.Y, 0.0f, 1.0f), Parameters->SolveWithCollision_ConeVelocityFalloff * 10.0f);
					VelocityScale *= FMath::Lerp(1.0f, Falloff, Parameters->SolveWithCollision_ConeVelocityFalloff);
				}
				InitialVelocity += Parameters->SolveWithCollision_ConeQuat.RotateVector(Direction) * VelocityScale;
			}

			if (Parameters->SolveWithCollision_PointVelocityEnabled != 0)
			{
				const FVector3f FallbackDir = ParticleSimulationContext.RandomUnitFloat3(i, 8);
				const FVector3f Delta = StartPosition - Parameters->SolveWithCollision_PointOrigin;
				const FVector3f Direction = ParticleSimulationContext.SafeNormalize(Delta, FallbackDir);
				const float VelocityScale = ParticleSimulationContext.RandomScaleBiasFloat(i, 9, Parameters->SolveWithCollision_PointVelocityScale, Parameters->SolveWithCollision_PointVelocityBias);
				InitialVelocity += Direction * VelocityScale;
			}

			bool bExhaustedCurrent = false;
			bool bExhaustedPrevious = false;
			FVector3f Position = IntegrateWithCollision(Parameters, FMath::Max(AgeData[i], UE_KINDA_SMALL_NUMBER), StartPosition, InitialVelocity, Wind, Acceleration, Drag, bExhaustedCurrent);
			FVector3f PreviousPosition = IntegrateWithCollision(Parameters, PreviousAgeData[i], PreviousStartPosition, InitialVelocity, Wind, Acceleration, Drag, bExhaustedPrevious);

			// Stop/Kill: align the two integrations so the velocity is zero rather than a jump back. Kill also marks dead.
			if (bExhaustedCurrent && bFreezeOnExhaust)
			{
				PreviousPosition = Position;
				if (bKillOnExhaust && AliveData != nullptr)
				{
					AliveData[i] = 0;
				}
			}

			ParticleSimulationContext.WriteParticleVariable(ModuleBuiltData->PositionVariableOffset, i, Position);
			ParticleSimulationContext.WriteParticleVariable(ModuleBuiltData->PreviousPositionVariableOffset, i, PreviousPosition);

			const FVector3f Velocity = (Position - PreviousPosition) * InvDeltaTime;
			ParticleSimulationContext.WriteParticleVariable(ModuleBuiltData->VelocityVariableOffset, i, Velocity);
			ParticleSimulationContext.WriteParticleVariable(ModuleBuiltData->PreviousVelocityVariableOffset, i, Velocity);
		}
	}

}

void UNiagaraStatelessModule_SolveVelocitiesAndForcesWithCollision::BuildEmitterData(const FNiagaraStatelessEmitterDataBuildContext& BuildContext) const
{
	using namespace NSMSolveWithCollisionPrivate;

	const NiagaraStateless::FPhysicsBuildData& PhysicsBuildData = BuildContext.GetTransientBuildData<NiagaraStateless::FPhysicsBuildData>();

	FModuleBuiltData* BuiltData = BuildContext.AllocateBuiltData<FModuleBuiltData>();
	if (!IsModuleEnabled())
	{
		return;
	}

	BuiltData->PhysicsData = PhysicsBuildData;

	const FNiagaraStatelessGlobals& StatelessGlobals = FNiagaraStatelessGlobals::Get();
	BuiltData->PositionVariableOffset			= BuildContext.FindParticleVariableIndex(StatelessGlobals.PositionVariable);
	BuiltData->VelocityVariableOffset			= BuildContext.FindParticleVariableIndex(StatelessGlobals.VelocityVariable);
	BuiltData->PreviousPositionVariableOffset	= BuildContext.FindParticleVariableIndex(StatelessGlobals.PreviousPositionVariable);
	BuiltData->PreviousVelocityVariableOffset	= BuildContext.FindParticleVariableIndex(StatelessGlobals.PreviousVelocityVariable);

	for (int32 Slot = 0; Slot < MaxCollisionPlanes; ++Slot)
	{
		BuiltData->PlaneEnabled |= IsPlaneEnabled(Slot) ? 1u << Slot : 0u;
		BuiltData->Planes[Slot] = BuildContext.ConvertDistributionToRange(GetPlane(Slot), FNiagaraDistributionRangeVector4::GetDefaultValue());
	}
	BuiltData->Restitution			= Restitution;
	BuiltData->Friction				= Friction;
	BuiltData->MaxBounces			= FMath::Clamp(MaxBounces, 0, 8);
	BuiltData->MaxBouncesReaction	= MaxBouncesReaction;
	BuiltData->RestVelocity			= RestVelocity;

	const bool bAttributesUsed =
		BuiltData->PositionVariableOffset != INDEX_NONE ||
		BuiltData->VelocityVariableOffset != INDEX_NONE ||
		BuiltData->PreviousPositionVariableOffset != INDEX_NONE ||
		BuiltData->PreviousVelocityVariableOffset != INDEX_NONE;

	if (bAttributesUsed)
	{
		BuildContext.AddParticleSimulationExecSimulate(&ParticleSimulate);
	}
}

void UNiagaraStatelessModule_SolveVelocitiesAndForcesWithCollision::BuildShaderParameters(FNiagaraStatelessShaderParametersBuilder& ShaderParametersBuilder) const
{
	ShaderParametersBuilder.AddParameterNestedStruct<FParameters>();
}

void UNiagaraStatelessModule_SolveVelocitiesAndForcesWithCollision::SetShaderParameters(const FNiagaraStatelessSetShaderParameterContext& SetShaderParameterContext) const
{
	using namespace NSMSolveWithCollisionPrivate;

	const FModuleBuiltData* ModuleBuiltData = SetShaderParameterContext.ReadBuiltData<FModuleBuiltData>();
	const NiagaraStateless::FPhysicsBuildData& PhysicsData = ModuleBuiltData->PhysicsData;

	FParameters* Parameters = SetShaderParameterContext.GetParameterNestedStruct<FParameters>();
	SetShaderParameterContext.ConvertRangeToScaleBias(PhysicsData.MassRange, Parameters->SolveWithCollision_MassScale, Parameters->SolveWithCollision_MassBias);
	SetShaderParameterContext.ConvertRangeToScaleBias(PhysicsData.DragRange, Parameters->SolveWithCollision_DragScale, Parameters->SolveWithCollision_DragBias);

	// Linear velocity (with the separate velocity scale applied), wind, acceleration and gravity.
	SetShaderParameterContext.TransformVectorNoScaleRangeToScaleBias(PhysicsData.LinearVelocityRange, PhysicsData.LinearVelocityCoordinateSpace, Parameters->SolveWithCollision_VelocityScale, Parameters->SolveWithCollision_VelocityBias);
	const float LinearVelocityScale = SetShaderParameterContext.ConvertRangeToValue(PhysicsData.LinearVelocityScale);
	Parameters->SolveWithCollision_VelocityScale *= LinearVelocityScale;
	Parameters->SolveWithCollision_VelocityBias *= LinearVelocityScale;

	SetShaderParameterContext.TransformVectorNoScaleRangeToScaleBias(PhysicsData.WindRange, PhysicsData.WindCoordinateSpace, Parameters->SolveWithCollision_WindScale, Parameters->SolveWithCollision_WindBias);
	SetShaderParameterContext.TransformVectorNoScaleRangeToScaleBias(PhysicsData.AccelerationRange, PhysicsData.AccelerationCoordinateSpace, Parameters->SolveWithCollision_AccelerationScale, Parameters->SolveWithCollision_AccelerationBias);
	SetShaderParameterContext.TransformVectorNoScaleRangeToScaleBias(PhysicsData.GravityRange, ENiagaraCoordinateSpace::World, Parameters->SolveWithCollision_GravityScale, Parameters->SolveWithCollision_GravityBias);

	const FNiagaraStatelessSpaceTransforms& SpaceTransforms = SetShaderParameterContext.GetSpaceTransforms();

	// Cone velocity
	Parameters->SolveWithCollision_ConeVelocityEnabled = PhysicsData.bConeVelocity ? 1 : 0;
	{
		FQuat4f LocalConeQuat;
		if (PhysicsData.bUseConeConeRotator)
		{
			LocalConeQuat = SetShaderParameterContext.ConvertRangeToValue(PhysicsData.ConeRotator).Quaternion();
		}
		else
		{
			const FVector3f ConeDirection = SetShaderParameterContext.ConvertRangeToValue(PhysicsData.ConeDirection);
			LocalConeQuat = NiagaraStateless::DirectionToQuat(ConeDirection);
		}

		Parameters->SolveWithCollision_ConeQuat				= SpaceTransforms.TransformRotation(PhysicsData.ConeCoordinateSpace, LocalConeQuat);
		SetShaderParameterContext.ConvertRangeToScaleBias(PhysicsData.ConeVelocityRange, Parameters->SolveWithCollision_ConeVelocityScale, Parameters->SolveWithCollision_ConeVelocityBias);
		Parameters->SolveWithCollision_ConeAngleScale		= (PhysicsData.ConeOuterAngle - PhysicsData.ConeInnerAngle) * (UE_PI / 360.0f);
		Parameters->SolveWithCollision_ConeAngleBias		= PhysicsData.ConeInnerAngle * (UE_PI / 360.0f);
		Parameters->SolveWithCollision_ConeVelocityFalloff	= PhysicsData.ConeVelocityFalloff;

		const float ConeVelocityScale = SetShaderParameterContext.ConvertRangeToValue(PhysicsData.ConeVelocityScale);
		Parameters->SolveWithCollision_ConeVelocityScale *= ConeVelocityScale;
		Parameters->SolveWithCollision_ConeVelocityBias  *= ConeVelocityScale;
	}

	// Point velocity
	Parameters->SolveWithCollision_PointVelocityEnabled = PhysicsData.bPointVelocity ? 1 : 0;
	{
		SetShaderParameterContext.ConvertRangeToScaleBias(PhysicsData.PointVelocityRange, Parameters->SolveWithCollision_PointVelocityScale, Parameters->SolveWithCollision_PointVelocityBias);
		Parameters->SolveWithCollision_PointOrigin = SetShaderParameterContext.TransformPositionRangeToValue(PhysicsData.PointOrigin, PhysicsData.PointCoordinateSpace);

		const float PointVelocityScale = SetShaderParameterContext.ConvertRangeToValue(PhysicsData.PointVelocityScale);
		Parameters->SolveWithCollision_PointVelocityScale *= PointVelocityScale;
		Parameters->SolveWithCollision_PointVelocityBias  *= PointVelocityScale;
	}

	int32 NumPlanes = 0;
	for (int32 Slot = 0; Slot < MaxCollisionPlanes; ++Slot)
	{
		if ( (ModuleBuiltData->PlaneEnabled & (1u << Slot)) == 0u )
		{
			continue;
		}
		
		const FVector4f Plane = SetShaderParameterContext.ConvertRangeToValue(ModuleBuiltData->Planes[Slot]);
		const FVector3f PlaneNormal(Plane.X, Plane.Y, Plane.Z);
		const float PlaneNormalLength = PlaneNormal.Size();
		if (PlaneNormalLength < 1.0e-6f)
		{
			continue;
		}

		Parameters->SolveWithCollision_Planes[NumPlanes].X = PlaneNormal.X / PlaneNormalLength;
		Parameters->SolveWithCollision_Planes[NumPlanes].Y = PlaneNormal.Y / PlaneNormalLength;
		Parameters->SolveWithCollision_Planes[NumPlanes].Z = PlaneNormal.Z / PlaneNormalLength;
		Parameters->SolveWithCollision_Planes[NumPlanes].W = Plane.W       / PlaneNormalLength;
		++NumPlanes;
	}
	for (int32 PadIndex = NumPlanes; PadIndex < MaxCollisionPlanes; ++PadIndex)
	{
		Parameters->SolveWithCollision_Planes[PadIndex] = FVector4f::Zero();
	}

	Parameters->SolveWithCollision_NumPlanes			= NumPlanes;
	Parameters->SolveWithCollision_Restitution			= ModuleBuiltData->Restitution;
	Parameters->SolveWithCollision_Friction				= ModuleBuiltData->Friction;
	Parameters->SolveWithCollision_MaxBounces			= ModuleBuiltData->MaxBounces;
	Parameters->SolveWithCollision_MaxBouncesReaction	= static_cast<uint32>(ModuleBuiltData->MaxBouncesReaction);
	Parameters->SolveWithCollision_RestVelocity			= ModuleBuiltData->RestVelocity;
}

#if WITH_EDITORONLY_DATA
const TCHAR* UNiagaraStatelessModule_SolveVelocitiesAndForcesWithCollision::GetShaderTemplatePath() const
{
	return TEXT("/Plugin/NiagaraLightweight/Private/Modules/NiagaraStatelessModule_SolveVelocitiesAndForcesWithCollision.ush");
}

void UNiagaraStatelessModule_SolveVelocitiesAndForcesWithCollision::GetOutputVariables(TArray<FNiagaraVariableBase>& OutVariables, EVariableFilter Filter) const
{
	const FNiagaraStatelessGlobals& StatelessGlobals = FNiagaraStatelessGlobals::Get();
	OutVariables.AddUnique(StatelessGlobals.PositionVariable);
	OutVariables.AddUnique(StatelessGlobals.VelocityVariable);
	OutVariables.AddUnique(StatelessGlobals.PreviousPositionVariable);
	OutVariables.AddUnique(StatelessGlobals.PreviousVelocityVariable);
}
#endif

#if WITH_EDITOR
void UNiagaraStatelessModule_SolveVelocitiesAndForcesWithCollision::DrawDebug(const FNiagaraStatelessDrawDebugContext& DrawDebugContext) const
{
	static const FColor PlanePalette[] =
	{
		FColor(255,  80,  80), FColor( 80, 220,  80), FColor( 80, 140, 255),
		FColor(255, 210,  80), FColor(220, 100, 220), FColor( 80, 220, 220),
		FColor(255, 150,  60), FColor(180, 180, 255),
	};
	constexpr int32 PaletteSize = UE_ARRAY_COUNT(PlanePalette);
	constexpr float GridRadii[] = { 100.0f, 200.0f, 300.0f };

	for (int32 Index = 0; Index < MaxCollisionPlanes; ++Index)
	{
		if (!IsPlaneEnabled(Index))
		{
			continue;
		}
		const FNiagaraDistributionRangeVector4& Plane = GetPlane(Index);
		if (!Plane.IsConstant())
		{
			continue;
		}

		const FVector4f Value = Plane.Min;
		const FVector3f AuthoredNormal(Value.X, Value.Y, Value.Z);
		const float Length = AuthoredNormal.Size();
		if (Length < 1.0e-6f)
		{
			continue;
		}
		const FVector3f Normal = AuthoredNormal / Length;
		const float Distance = Value.W / Length;
		const FVector3f PlanePoint = Normal * Distance;

		const FColor Color = PlanePalette[Index % PaletteSize];
		const FVector WorldPoint = DrawDebugContext.TransformPosition(PlanePoint);
		const FVector WorldNormal = DrawDebugContext.TransformVectorNoScale(Normal);
		const FQuat WorldRotation = FQuat::FindBetweenNormals(FVector::ZAxisVector, WorldNormal);

		DrawDebugContext.DrawArrow(WorldPoint, WorldNormal * 100.0f, Color);
		for (const float Radius : GridRadii)
		{
			DrawDebugContext.DrawCircle(WorldPoint, WorldRotation, Radius, Color);
		}
	}
}
#endif
