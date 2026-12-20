// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
#include "NiagaraStandardConversionMappings.h"
#include "NiagaraStandardConversionGraph.h"
#include "NiagaraStandardConversionAudit.h"
#include "NiagaraNodeFunctionCall.h"
#include "Stateless/NiagaraStatelessEmitter.h"
#include "Stateless/Modules/NiagaraStatelessModule_InitializeParticle.h"
#include "Stateless/Modules/NiagaraStatelessModule_ShapeLocation.h"
#include "Stateless/Modules/NiagaraStatelessModule_AddVelocity.h"
#include "Stateless/Modules/NiagaraStatelessModule_GravityForce.h"
#include "Stateless/Modules/NiagaraStatelessModule_AccelerationForce.h"
#include "Stateless/Modules/NiagaraStatelessModule_Drag.h"
#include "Stateless/Modules/NiagaraStatelessModule_CurlNoiseForce.h"
#include "Stateless/Modules/NiagaraStatelessModule_ScaleColor.h"
#include "Stateless/Modules/NiagaraStatelessModule_ScaleSpriteSize.h"
#include "Stateless/Modules/NiagaraStatelessModule_ScaleMeshSize.h"
#include "Stateless/Modules/NiagaraStatelessModule_SpriteRotationRate.h"
#include "Stateless/Modules/NiagaraStatelessModule_MeshRotationRate.h"
#include "Stateless/Modules/NiagaraStatelessModule_InitialMeshOrientation.h"
#include "Stateless/Modules/NiagaraStatelessModule_MeshIndex.h"
#include "Stateless/Modules/NiagaraStatelessModule_CameraOffset.h"
#include "Stateless/Modules/NiagaraStatelessModule_DynamicMaterialParameters.h"
#include "Stateless/Modules/NiagaraStatelessModule_LightAttributes.h"
#include "Stateless/Modules/NiagaraStatelessModule_ScaleRibbonWidth.h"
#include "Stateless/Modules/NiagaraStatelessModule_SpriteFacingAndAlignment.h"
#include "Stateless/Modules/NiagaraStatelessModule_ScaleSpriteSizeBySpeed.h"
#include "Stateless/Modules/NiagaraStatelessModule_ScaleMeshSizeBySpeed.h"
#include "Stateless/Modules/NiagaraStatelessModule_ApplyOwnerScaleToAttributes.h"
#include "Stateless/Modules/NiagaraStatelessModule_SubUVAnimation.h"
#include "Stateless/Modules/NiagaraStatelessModule_DecalAttributes.h"
#include "UObject/UnrealType.h"

namespace NiagaraStandardConversion::Mappings
{
	constexpr ENiagaraScriptUsage Spawn = ENiagaraScriptUsage::ParticleSpawnScript;
	constexpr ENiagaraScriptUsage Update = ENiagaraScriptUsage::ParticleUpdateScript;
	constexpr ENiagaraScriptUsage EmitterUpdate = ENiagaraScriptUsage::EmitterUpdateScript;
	template<typename T> const T* Enabled(const UNiagaraStatelessEmitter& Source)
	{
		const T* Module = Cast<T>(Source.GetModule(T::StaticClass()));
		return Module && Module->IsModuleEnabled() ? Module : nullptr;
	}
	static const TCHAR* Space(ENiagaraCoordinateSpace Value, TArray<FString>& Errors)
	{
		switch (Value)
		{
		case ENiagaraCoordinateSpace::Local: return TEXT("Local");
		case ENiagaraCoordinateSpace::World: return TEXT("World");
		case ENiagaraCoordinateSpace::Simulation: return TEXT("Simulation");
		default: Errors.Add(TEXT("Unknown coordinate space.")); return TEXT("Simulation");
		}
	}
	static bool ScalarRange(const FNiagaraDistributionRangeFloat& Value, const TCHAR* Name, TArray<FString>& Errors)
	{
		if (Value.IsBinding()) { return true; }
		if ((!Value.IsConstant() && !Value.IsRange()) || !FMath::IsFinite(Value.Min) || !FMath::IsFinite(Value.Max) ||
			Value.Max < Value.Min || (Value.IsConstant() && Value.Min != Value.Max))
		{
			Errors.Add(FString(Name) + TEXT(": requires a valid constant, range or typed binding."));
			return false;
		}
		return true;
	}
	static void Lifecycle(FGraphBuilder& G, const FNiagaraEmitterStateData& S, TArray<FString>& Errors, TArray<FString>& Warnings)
	{
		const TSet<FName> Fields = { TEXT("InactiveResponse"), TEXT("LoopBehavior"), TEXT("LoopCount"), TEXT("LoopDurationMode"),
			TEXT("LoopDuration"), TEXT("LoopDelay"), TEXT("bLoopDelayEnabled"), TEXT("bRecalculateDurationEachLoop"),
			TEXT("bDelayFirstLoopOnly"), TEXT("bRecalculateDelayEachLoop") };
		const FNiagaraEmitterStateData Default;
		for (TFieldIterator<FProperty> It(FNiagaraEmitterStateData::StaticStruct()); It; ++It)
		{
			if (It->HasAnyPropertyFlags(CPF_Edit) && !Fields.Contains(It->GetFName()) && !It->Identical_InContainer(&S, &Default))
			{
				Errors.Add(TEXT("Emitter State.") + It->GetName() + TEXT(": no standard input mapping is implemented."));
			}
		}
		if ((S.LoopBehavior != ENiagaraLoopBehavior::Once && S.LoopBehavior != ENiagaraLoopBehavior::Multiple && S.LoopBehavior != ENiagaraLoopBehavior::Infinite) ||
			(S.LoopBehavior == ENiagaraLoopBehavior::Multiple && S.LoopCount < 1) ||
			(S.LoopBehavior == ENiagaraLoopBehavior::Once && S.LoopDurationMode != ENiagaraLoopDurationMode::Fixed && S.LoopDurationMode != ENiagaraLoopDurationMode::Infinite) ||
			(S.InactiveResponse != ENiagaraEmitterInactiveResponse::Complete && S.InactiveResponse != ENiagaraEmitterInactiveResponse::Kill))
		{
			Errors.Add(TEXT("Invalid emitter lifecycle settings."));
			return;
		}
		const bool bVariableDelay = !S.LoopDelay.IsConstant() && (!S.LoopDelay.IsRange() || S.LoopDelay.Min != S.LoopDelay.Max);
		if (S.LoopBehavior != ENiagaraLoopBehavior::Once && S.bLoopDelayEnabled && !S.bDelayFirstLoopOnly &&
			S.bRecalculateDelayEachLoop && bVariableDelay)
		{
			Errors.Add(TEXT("Emitter State: Recalculate Delay Each Loop has no independent stock input mapping for a variable delay."));
			return;
		}
		UNiagaraNodeFunctionCall* Node = G.AddModule(TEXT("/Niagara/Modules/Emitter/EmitterState.EmitterState"), EmitterUpdate);
		if (Node)
		{
			G.SetEnum(*Node, TEXT("Life Cycle Mode"), TEXT("Self"));
			G.SetEnum(*Node, TEXT("Inactive Response"), S.InactiveResponse == ENiagaraEmitterInactiveResponse::Kill ?
				TEXT("Kill (Emitter and Particles Die Immediately)") : TEXT("Complete (Let Particles Finish then Kill Emitter)"));
			G.SetEnum(*Node, TEXT("Loop Behavior"), S.LoopBehavior == ENiagaraLoopBehavior::Once ? TEXT("Once") :
				S.LoopBehavior == ENiagaraLoopBehavior::Multiple ? TEXT("Multiple") : TEXT("Infinite"));
			const bool InfiniteDuration = S.LoopBehavior == ENiagaraLoopBehavior::Once && S.LoopDurationMode == ENiagaraLoopDurationMode::Infinite;
			if (S.LoopBehavior == ENiagaraLoopBehavior::Once) { G.SetEnum(*Node, TEXT("Loop Duration Mode"), InfiniteDuration ? TEXT("Infinite") : TEXT("Fixed")); }
			if (!InfiniteDuration && ScalarRange(S.LoopDuration, TEXT("Loop Duration"), Errors)) { G.SetDistribution(*Node, TEXT("Loop Duration"), S.LoopDuration); }
			if (S.LoopBehavior == ENiagaraLoopBehavior::Multiple) { G.SetInt(*Node, TEXT("Loop Count"), S.LoopCount); }
			G.SetEditCondition(*Node, TEXT("Loop Delay"), S.bLoopDelayEnabled);
			if (S.bLoopDelayEnabled)
			{
				if (ScalarRange(S.LoopDelay, TEXT("Loop Delay"), Errors)) { G.SetDistribution(*Node, TEXT("Loop Delay"), S.LoopDelay); }
				if (S.LoopBehavior != ENiagaraLoopBehavior::Once) { G.SetBool(*Node, TEXT("Delay First Loop Only"), S.bDelayFirstLoopOnly); }
				if (S.LoopDelay.IsRange()) { Warnings.Add(TEXT("Loop-delay random evaluation follows the standard Emitter State module; Lightweight's delay clock can differ.")); }
			}
			if (S.LoopBehavior != ENiagaraLoopBehavior::Once) { G.SetBool(*Node, TEXT("Recalculate Duration Each Loop"), S.bRecalculateDurationEachLoop); }
		}
		if (UNiagaraNodeFunctionCall* Particle = G.AddModule(TEXT("/Niagara/Modules/Update/Lifetime/ParticleState.ParticleState"), Update))
		{
			G.SetBool(*Particle, TEXT("Kill Particles When Lifetime Has Elapsed"), true);
		}
	}
	static void Spawning(FGraphBuilder& G, UNiagaraStatelessEmitter& Source, TArray<FString>& Errors, TArray<FString>& Warnings)
	{
		for (int32 Index = 0; Index < Source.GetNumSpawnInfos(); ++Index)
		{
			const FNiagaraStatelessSpawnInfo* S = Source.GetSpawnInfoByIndex(Index);
			if (!S || !S->bEnabled) { continue; }
			const bool Rate = S->Type == ENiagaraStatelessSpawnInfoType::Rate;
			if (!Rate && S->Type != ENiagaraStatelessSpawnInfoType::Burst) { Errors.Add(TEXT("Unknown spawn-info type.")); continue; }
			if (Rate && S->bLoopCountLimitEnabled) { Errors.Add(TEXT("Spawn Rate has no stock Loop Count Limit input.")); continue; }
			UNiagaraNodeFunctionCall* Node = G.AddModule(Rate ? TEXT("/Niagara/Modules/Emitter/SpawnRate.SpawnRate") :
				TEXT("/Niagara/Modules/Emitter/SpawnBurst_Instantaneous.SpawnBurst_Instantaneous"), EmitterUpdate);
			if (!Node) { continue; }
			G.SetEditCondition(*Node, TEXT("Spawn Probability"), S->bSpawnProbabilityEnabled);
			if (S->bSpawnProbabilityEnabled)
			{
				G.SetDistribution(*Node, TEXT("Spawn Probability"), S->SpawnProbability);
				Warnings.Add(TEXT("Spawn probability is mapped to the stock spawn module; its scheduling/random clock differs from Lightweight."));
			}
			if (Rate) { G.SetDistribution(*Node, TEXT("SpawnRate"), S->Rate); }
			else
			{
				G.SetDistribution(*Node, TEXT("Spawn Count"), S->Amount);
				G.SetDistribution(*Node, TEXT("Spawn Time"), S->SpawnTime);
				G.SetEditCondition(*Node, TEXT("Loop Count Limit"), S->bLoopCountLimitEnabled);
				if (S->bLoopCountLimitEnabled) { G.SetDistribution(*Node, TEXT("Loop Count Limit"), S->LoopCountLimit); }
			}
		}
	}
	static void InitScalar(FGraphBuilder& G, UNiagaraNodeFunctionCall& Node, const TCHAR* Name,
		const FNiagaraDistributionRangeFloat& Value, TArray<FString>& Errors)
	{
		if (!ScalarRange(Value, Name, Errors)) { return; }
		const FString Mode = FString(Name) + TEXT(" Mode");
		G.SetEnum(Node, *Mode, Value.IsRange() ? TEXT("Random") : TEXT("Direct Set"));
		if (Value.IsRange())
		{
			G.SetFloat(Node, *(FString(Name) + TEXT(" Min")), Value.Min);
			G.SetFloat(Node, *(FString(Name) + TEXT(" Max")), Value.Max);
		}
		else { G.SetDistribution(Node, Name, Value); }
	}
	template<typename T>
	static void InitSize(FGraphBuilder& G, UNiagaraNodeFunctionCall& Node, const T& Value, bool Mesh, TArray<FString>& Errors)
	{
		const TCHAR* Mode = Mesh ? TEXT("Mesh Scale Mode") : TEXT("Sprite Size Mode");
		const bool Uniform = Value.IsUniform();
		if (!Value.IsBinding())
		{
			if ((!Value.IsConstant() && !Value.IsRange()) || (Value.IsConstant() && Value.Min != Value.Max))
			{
				Errors.Add(FString(Mode) + TEXT(": requires a well-formed constant/range or typed binding."));
				return;
			}
			for (int32 Channel = 0; Channel < Value.GetBaseNumberOfChannels(); ++Channel)
			{
				if (!FMath::IsFinite(Value.Min[Channel]) || !FMath::IsFinite(Value.Max[Channel]) ||
					(Uniform && (Value.Min[Channel] != Value.Min.X || Value.Max[Channel] != Value.Max.X)))
				{
					Errors.Add(FString(Mode) + TEXT(": malformed numeric/uniform endpoints."));
					return;
				}
			}
		}
		G.SetEnum(Node, Mode, Value.IsRange() ? (Uniform ? TEXT("Random Uniform") : TEXT("Random Non-Uniform")) :
			(Uniform ? TEXT("Uniform") : TEXT("Non-Uniform")));
		if (!Value.IsRange())
		{
			if (Uniform && Value.IsConstant())
			{
				G.SetFloat(Node, Mesh ? TEXT("Mesh Uniform Scale") : TEXT("Uniform Sprite Size"), Value.Min.X);
			}
			else { G.SetDistribution(Node, Mesh ? TEXT("Mesh Scale") : TEXT("Sprite Size"), Value); }
			return;
		}
		if (Uniform)
		{
			G.SetFloat(Node, Mesh ? TEXT("Mesh Uniform Scale Min") : TEXT("Uniform Sprite Size Min"), Value.Min.X);
			G.SetFloat(Node, Mesh ? TEXT("Mesh Uniform Scale Max") : TEXT("Uniform Sprite Size Max"), Value.Max.X);
		}
		else
		{
			T Minimum, Maximum;
			Minimum.InitConstant(Value.Min);
			Maximum.InitConstant(Value.Max);
			G.SetDistribution(Node, Mesh ? TEXT("Mesh Scale Min") : TEXT("Sprite Size Min"), Minimum);
			G.SetDistribution(Node, Mesh ? TEXT("Mesh Scale Max") : TEXT("Sprite Size Max"), Maximum);
		}
	}
	static void Initialize(FGraphBuilder& G, const UNiagaraStatelessEmitter& Emitter, const UNiagaraStatelessModule_InitializeParticle& S,
		TArray<FString>& Errors)
	{
		UNiagaraNodeFunctionCall* Node = G.AddModule(TEXT("/Niagara/Modules/Spawn/Initialization/V2/InitializeParticle.InitializeParticle"), Spawn);
		if (!Node) { return; }
		InitScalar(G, *Node, TEXT("Lifetime"), S.LifetimeDistribution, Errors);
		InitScalar(G, *Node, TEXT("Mass"), S.MassDistribution, Errors);
		G.SetEnum(*Node, TEXT("Color Mode"), TEXT("Direct Set"));
		G.SetDistribution(*Node, TEXT("Color"), S.ColorDistribution);
		G.SetEnum(*Node, TEXT("Position Mode"), TEXT("Simulation Position"));
		const bool ZeroPosition = S.InitialPositionDistribution.IsConstant() && !S.InitialPositionDistribution.Values.IsEmpty() &&
			!S.InitialPositionDistribution.Values.ContainsByPredicate([](const FVector3f& V) { return V != FVector3f::ZeroVector; });
		G.SetEditCondition(*Node, TEXT("Position Offset"), !ZeroPosition);
		if (!ZeroPosition)
		{
			const FNiagaraDistributionVector3& Offset = S.InitialPositionDistribution;
			G.SetDistribution(*Node, TEXT("Position Offset"), Offset);
			G.SetEnum(*Node, TEXT("Position Offset Coordinate Space"), TEXT("Simulation"));
		}
		InitSize(G, *Node, S.SpriteSizeDistribution, false, Errors);
		InitSize(G, *Node, S.MeshScaleDistribution, true, Errors);
		G.SetEnum(*Node, TEXT("Sprite Rotation Mode"), S.SpriteRotationDistribution.IsRange() ? TEXT("Random Angle (Degrees)") : TEXT("Direct Angle (Degrees)"));
		if (S.SpriteRotationDistribution.IsRange())
		{
			G.SetFloat(*Node, TEXT("Sprite Rotation Angle Min"), S.SpriteRotationDistribution.Min);
			G.SetFloat(*Node, TEXT("Sprite Rotation Angle Max"), S.SpriteRotationDistribution.Max);
		}
		else { G.SetDistribution(*Node, TEXT("Sprite Rotation Angle"), S.SpriteRotationDistribution); }
		const bool Ribbon = S.bWriteRibbonWidth || Enabled<UNiagaraStatelessModule_ScaleRibbonWidth>(Emitter);
		G.SetEnum(*Node, TEXT("Ribbon Width Mode"), Ribbon ? TEXT("Direct Set") : TEXT("Unset"));
		if (Ribbon) { G.SetDistribution(*Node, TEXT("Ribbon Width"), S.RibbonWidthDistribution); }
		if (const UNiagaraStatelessModule_MeshIndex* Index = Enabled<UNiagaraStatelessModule_MeshIndex>(Emitter))
		{
			// SelectionMode, not the inactive distribution or cached weights, controls native selection.
			if (Index->SelectionMode != ENSMMeshIndexSelectionMode::Standard)
			{
				Errors.Add(Index->SelectionMode == ENSMMeshIndexSelectionMode::Weighted ?
					TEXT("Weighted mesh index has no implemented stock input mapping.") : TEXT("Mesh index has an unknown selection mode."));
				return;
			}
			G.SetEnum(*Node, TEXT("Mesh Renderer Array Visibility Mode"), TEXT("Direct Set"));
			G.SetDistribution(*Node, TEXT("Mesh Renderer Mesh Index"), Index->MeshIndex);
			ReportModuleAudit(*Index, { TEXT("SelectionMode"), TEXT("MeshIndex") }, Errors);
		}
		ReportModuleAudit(S, { TEXT("LifetimeDistribution"), TEXT("MassDistribution"), TEXT("ColorDistribution"), TEXT("InitialPositionDistribution"),
			TEXT("SpriteSizeDistribution"), TEXT("SpriteRotationDistribution"), TEXT("MeshScaleDistribution"), TEXT("bWriteRibbonWidth"), TEXT("RibbonWidthDistribution") }, Errors);
	}
	static void Shape(FGraphBuilder& G, const UNiagaraStatelessModule_ShapeLocation& S, TArray<FString>& Errors, TArray<FString>& Warnings)
	{
		UNiagaraNodeFunctionCall* N = G.AddModule(TEXT("/Niagara/Modules/Spawn/Location/V2/ShapeLocation.ShapeLocation"), Spawn);
		if (!N) { return; }
		TSet<FName> Fields = { TEXT("ShapePrimitive"), TEXT("CoordinateSpace"), TEXT("ShapeRotation"),
			TEXT("ShapeScale"), TEXT("TransformOffset"), TEXT("TransformOffsetScale") };
		const FNiagaraDistributionRangeFloat* Thickness = nullptr;
		ENSM_SurfaceExpansionMode Expansion = ENSM_SurfaceExpansionMode::Centered;
		bool Surface = false;
		const bool BoxBand = S.ShapePrimitive == ENSM_ShapePrimitive::Box && S.bBoxSurfaceOnly;
		switch (S.ShapePrimitive)
		{
		case ENSM_ShapePrimitive::Sphere:
			G.SetEnum(*N, TEXT("Shape Primitive"), TEXT("Sphere"));
			G.SetEnum(*N, TEXT("Sphere Distribution"), TEXT("Random"));
			G.SetDistribution(*N, TEXT("Sphere Radius"), S.SphereRadius);
			G.SetFloat(*N, TEXT("Sphere Surface Distribution"), 1);
			G.SetVector2(*N, TEXT("Hemisphere Distribution"), FVector2f(1));
			Fields.Add(TEXT("SphereRadius")); break;
		case ENSM_ShapePrimitive::Cylinder:
			G.SetEnum(*N, TEXT("Shape Primitive"), TEXT("Cylinder"));
			G.SetEnum(*N, TEXT("Cylinder Distribution"), TEXT("Random"));
			G.SetDistribution(*N, TEXT("Cylinder Height"), S.CylinderHeight);
			G.SetDistribution(*N, TEXT("Cylinder Radius"), S.CylinderRadius);
			G.SetDistribution(*N, TEXT("Cylinder Height Midpoint"), S.CylinderHeightMidpoint);
			G.SetBool(*N, TEXT("Enable Lathe Profile"), false);
			Surface = S.bCylinderSurfaceOnly;
			Thickness = &S.CylinderSurfaceThickness;
			Expansion = S.CylinderSurfaceExpansion;
			Fields.Append({ TEXT("CylinderHeight"), TEXT("CylinderRadius"), TEXT("CylinderHeightMidpoint"),
				TEXT("bCylinderSurfaceOnly"), TEXT("bCylinderSurfaceOnlyIncludeEndCaps"), TEXT("CylinderSurfaceExpansion"), TEXT("CylinderSurfaceThickness") }); break;
		case ENSM_ShapePrimitive::Box:
			G.SetEnum(*N, TEXT("Shape Primitive"), TEXT("Box / Plane"));
			G.SetEnum(*N, TEXT("Box / Plane Mode"), TEXT("Box"));
			if (BoxBand)
			{
				// Lightweight scales box dimensions before applying the unscaled distance band.
				// Fold that scale into the stock size input so the band is not scaled again.
				UNiagaraNodeFunctionCall* Product = G.SetDynamic(*N, TEXT("Box Size"), FNiagaraTypeDefinition::GetVec3Def(), TEXT("/Niagara/DynamicInputs/Multiply/Multiply_Vector.Multiply_Vector"));
				if (Product) { G.SetDistribution(*Product, TEXT("A"), S.BoxSize); G.SetDistribution(*Product, TEXT("B"), S.ShapeScale); }
			}
			else { G.SetDistribution(*N, TEXT("Box Size"), S.BoxSize); }
			G.SetVector(*N, TEXT("Box Midpoint"), FVector3f(0.5f));
			Surface = S.bBoxSurfaceOnly; Thickness = &S.BoxSurfaceThickness; Expansion = S.BoxSurfaceExpansion;
			Fields.Append({ TEXT("BoxSize"), TEXT("bBoxSurfaceOnly"), TEXT("BoxSurfaceExpansion"), TEXT("BoxSurfaceThickness") }); break;
		case ENSM_ShapePrimitive::Plane:
			G.SetEnum(*N, TEXT("Shape Primitive"), TEXT("Box / Plane"));
			G.SetEnum(*N, TEXT("Box / Plane Mode"), TEXT("Plane"));
			G.SetDistribution(*N, TEXT("Plane Size"), S.PlaneSize);
			G.SetVector2(*N, TEXT("Plane Midpoint"), FVector2f(0.5f));
			Surface = S.bPlaneEdgesOnly; Thickness = &S.PlaneEdgeThickness; Expansion = S.PlaneEdgeExpansion;
			Fields.Append({ TEXT("PlaneSize"), TEXT("bPlaneEdgesOnly"), TEXT("PlaneEdgeExpansion"), TEXT("PlaneEdgeThickness") }); break;
		case ENSM_ShapePrimitive::Ring:
			G.SetEnum(*N, TEXT("Shape Primitive"), TEXT("Ring / Disc"));
			G.SetEnum(*N, TEXT("Ring / Disc Mode"), TEXT("Circle"));
			G.SetEnum(*N, TEXT("Ring / Disc Distribution Mode"), TEXT("Random"));
			G.SetDistribution(*N, TEXT("Ring Radius"), S.RingRadius);
			G.SetDistribution(*N, TEXT("Disc Coverage"), S.DiscCoverage);
			G.SetDistribution(*N, TEXT("U Distribution"), S.RingUDistribution);
			Fields.Append({ TEXT("RingRadius"), TEXT("DiscCoverage"), TEXT("RingUDistribution") }); break;
		default: Errors.Add(TEXT("Shape Location: unknown primitive.")); break;
		}
		if (Thickness)
		{
			if (S.ShapePrimitive == ENSM_ShapePrimitive::Plane)
			{
				if (Surface) { Errors.Add(TEXT("Shape Location: the stock Plane mode has no edge-only/band controls. No geometry workaround is generated.")); }
			}
			else { G.SetBool(*N, TEXT("Surface Only"), Surface); }
			if (Surface && S.ShapePrimitive != ENSM_ShapePrimitive::Plane)
			{
				const TCHAR* ExpansionName = Expansion == ENSM_SurfaceExpansionMode::Inner ? TEXT("Inside") :
					Expansion == ENSM_SurfaceExpansionMode::Centered ? TEXT("Centered") :
					Expansion == ENSM_SurfaceExpansionMode::Outside ? TEXT("Outside") : nullptr;
				if (!ExpansionName) { Errors.Add(TEXT("Shape Location: unknown surface expansion mode.")); }
				else if (S.ShapePrimitive == ENSM_ShapePrimitive::Box) { G.SetEnum(*N, TEXT("Surface Expansion Mode"), ExpansionName); }
				if (S.ShapePrimitive == ENSM_ShapePrimitive::Cylinder &&
					(!Thickness->IsConstant() || Thickness->Min != 0 || Thickness->Max != 0))
				{
					Errors.Add(TEXT("Shape Location: stock cylinder band thickness is a normalized whole-cylinder shrink, not Lightweight's distance band/expansion. Only zero-width cylinder surfaces have a direct mapping."));
				}
				else if (BoxBand)
				{
					// Native thickness changes the full box extent before the face's 0.5 factor.
					// Stock thickness is the physical slab depth: native distance / 2.
					UNiagaraNodeFunctionCall* Product = G.SetDynamic(*N, TEXT("Surface Only Band Thickness"), FNiagaraTypeDefinition::GetFloatDef(), TEXT("/Niagara/DynamicInputs/Multiply/Multiply_Float.Multiply_Float"));
					if (Product) { G.SetDistribution(*Product, TEXT("A"), *Thickness); G.SetFloat(*Product, TEXT("B"), 0.5f); }
				}
				else { G.SetDistribution(*N, TEXT("Surface Only Band Thickness"), *Thickness); }
				if (S.ShapePrimitive == ENSM_ShapePrimitive::Cylinder)
				{
					G.SetBool(*N, TEXT("Use Endcaps In Surface Only Mode"), S.bCylinderSurfaceOnlyIncludeEndCaps);
				}
			}
			else if (S.ShapePrimitive != ENSM_ShapePrimitive::Cylinder && Expansion != ENSM_SurfaceExpansionMode::Centered &&
				(!Thickness->IsConstant() || Thickness->Min != 0))
			{
				Errors.Add(TEXT("Shape Location: hidden box/plane expansion bias with Surface Only disabled has no direct stock control mapping; conversion was cancelled rather than changing the geometry."));
			}
		}
		// Native shape order is scale, rotation, then an independent simulation-space offset.
		G.SetEnum(*N, TEXT("Transform Method"), TEXT("Default"));
		G.SetEnum(*N, TEXT("Transform Order"), TEXT("Scale / Rotate / Offset"));
		// In local-space emitters the stock default divides shape dimensions by owner scale.
		// Lightweight dimensions are local. Override the compensation factor with one.
		G.SetEditCondition(*N, TEXT("Apply Owner Scale"), true);
		G.SetVector(*N, TEXT("Apply Owner Scale"), FVector3f::OneVector);
		G.SetEnum(*N, TEXT("Scale Mode"), TEXT("Default"));
		if (BoxBand) { G.SetVector(*N, TEXT("Non Uniform Scale"), FVector3f::OneVector); }
		else { G.SetDistribution(*N, TEXT("Non Uniform Scale"), S.ShapeScale); }
		G.SetEnum(*N, TEXT("Rotation Mode"), TEXT("Quaternion"));
		G.SetBool(*N, TEXT("Additional Quaternion Rotation"), false);
		G.SetBool(*N, TEXT("Invert Rotation Quaternion"), false);
		Space(S.CoordinateSpace, Errors);
		// Quaternion mode ignores the module's shared coordinate-space input. Adapt the
		// quaternion with stock inputs instead of silently writing an ineffective override.
		G.SetEnum(*N, TEXT("Rotation Coordinate Space"), TEXT("Simulation"));
		const auto SetRotation = [&](UNiagaraNodeFunctionCall& Parent, const TCHAR* Input)
		{
			if (S.ShapeRotation.IsBinding()) { G.SetLinked(Parent, Input, S.ShapeRotation.ParameterBinding); }
			else if (S.ShapeRotation.IsConstant() && S.ShapeRotation.Min == S.ShapeRotation.Max && !S.ShapeRotation.Min.ContainsNaN())
			{
				G.SetQuaternion(Parent, Input, S.ShapeRotation.Min.Quaternion());
			}
			else { Errors.Add(TEXT("Shape Location rotation requires a constant or typed quaternion binding; no generated fallback is permitted.")); }
		};
		if (S.CoordinateSpace == ENiagaraCoordinateSpace::World)
		{
			UNiagaraNodeFunctionCall* Product = G.SetDynamic(*N, TEXT("Rotation Quaternion"), FNiagaraTypeDefinition::GetQuatDef(), TEXT("/Niagara/DynamicInputs/Rotation/MultiplyQuaternion.MultiplyQuaternion"));
			UNiagaraNodeFunctionCall* Inverse = Product ? G.SetDynamic(*Product, TEXT("Quaternion A"), FNiagaraTypeDefinition::GetQuatDef(), TEXT("/Niagara/DynamicInputs/Rotation/InvertQuaternion.InvertQuaternion")) : nullptr;
			if (Inverse) { G.SetLinked(*Inverse, TEXT("Quat"), { FNiagaraTypeDefinition::GetQuatDef(), TEXT("Engine.Owner.Rotation") }); }
			if (Product) { SetRotation(*Product, TEXT("Quaternion B")); }
		}
		else { SetRotation(*N, TEXT("Rotation Quaternion")); }
		G.SetEnum(*N, TEXT("Offset Mode"), TEXT("Default"));
		G.SetEnum(*N, TEXT("Offset Coordinate Space"), TEXT("Simulation"));
		const auto SetOffset = [&](UNiagaraNodeFunctionCall& Parent, const TCHAR* Input)
		{
			if (S.TransformOffset.IsBinding() && S.TransformOffset.ParameterBinding.GetType() == FNiagaraTypeDefinition::GetPositionDef())
			{
				UNiagaraNodeFunctionCall* Convert = G.SetDynamic(Parent, Input, FNiagaraTypeDefinition::GetVec3Def(), TEXT("/Niagara/DynamicInputs/Transforms/ConvertPositionToVector.ConvertPositionToVector"));
				if (Convert) { G.SetDistribution(*Convert, TEXT("Input Position"), S.TransformOffset); }
			}
			else { const FNiagaraDistributionVector3& Offset = S.TransformOffset; G.SetDistribution(Parent, Input, Offset); }
		};
		if (S.TransformOffsetScale.IsConstant() && S.TransformOffsetScale.Min == FVector3f::OneVector && S.TransformOffsetScale.Max == FVector3f::OneVector)
		{
			SetOffset(*N, TEXT("Offset"));
		}
		else if (UNiagaraNodeFunctionCall* Product = G.SetDynamic(*N, TEXT("Offset"), FNiagaraTypeDefinition::GetVec3Def(), TEXT("/Niagara/DynamicInputs/Multiply/Multiply_Vector.Multiply_Vector")))
		{
			SetOffset(*Product, TEXT("A"));
			G.SetDistribution(*Product, TEXT("B"), S.TransformOffsetScale);
		}
		Warnings.Add(TEXT("Shape Location settings use the stock module. Spatial/random sampling and live transform timing can differ from Lightweight; no runtime emulation is added."));
		ReportModuleAudit(S, Fields, Errors);
	}
	static void Velocity(FGraphBuilder& G, const UNiagaraStatelessModule_AddVelocity& S, TArray<FString>& Errors)
	{
		Space(S.CoordinateSpace, Errors);
		UNiagaraNodeFunctionCall* N = G.AddModule(TEXT("/Niagara/Modules/Spawn/Velocity/AddVelocity.AddVelocity"), Spawn);
		if (!N) { return; }
		TSet<FName> Fields = { TEXT("VelocityType"), TEXT("CoordinateSpace") };
		if (S.VelocityType == ENSM_VelocityType::Linear)
		{
			G.SetEnum(*N, TEXT("Velocity Mode"), TEXT("Linear"));
			if (S.LinearVelocityScale.IsConstant() && S.LinearVelocityScale.Min == 1 && S.LinearVelocityScale.Max == 1)
			{
				G.SetDistribution(*N, TEXT("Velocity"), S.LinearVelocityDistribution);
			}
			else
			{
				UNiagaraNodeFunctionCall* Product = G.SetDynamic(*N, TEXT("Velocity"), FNiagaraTypeDefinition::GetVec3Def(), TEXT("/Niagara/DynamicInputs/Multiply/Multiply_Vector.Multiply_Vector"));
				if (Product)
				{
					G.SetDistribution(*Product, TEXT("A"), S.LinearVelocityDistribution);
					UNiagaraNodeFunctionCall* Broadcast = G.SetDynamic(*Product, TEXT("B"), FNiagaraTypeDefinition::GetVec3Def(), TEXT("/Niagara/DynamicInputs/TypeConversions/VectorFromFloat.VectorFromFloat"));
					if (Broadcast) { G.SetDistribution(*Broadcast, TEXT("Value"), S.LinearVelocityScale); }
				}
			}
			Fields.Append({ TEXT("LinearVelocityDistribution"), TEXT("LinearVelocityScale") });
		}
		else
		{
			const bool Cone = S.VelocityType == ENSM_VelocityType::InCone;
			if (!Cone && S.VelocityType != ENSM_VelocityType::FromPoint) { Errors.Add(TEXT("Add Velocity: unknown mode.")); return; }
			G.SetEnum(*N, TEXT("Velocity Mode"), Cone ? TEXT("In Cone") : TEXT("From Point"));
			const FNiagaraDistributionRangeFloat& Rate = Cone ? S.ConeVelocityDistribution : S.PointVelocityDistribution;
			const FNiagaraDistributionRangeFloat& Scale = Cone ? S.ConeVelocityScale : S.PointVelocityScale;
			if (Scale.IsConstant() && Scale.Min == 1 && Scale.Max == 1)
			{
				G.SetDistribution(*N, TEXT("Velocity Speed"), Rate);
			}
			else
			{
				UNiagaraNodeFunctionCall* Product = G.SetDynamic(*N, TEXT("Velocity Speed"), FNiagaraTypeDefinition::GetFloatDef(), TEXT("/Niagara/DynamicInputs/Multiply/Multiply_Float.Multiply_Float"));
				if (Product) { G.SetDistribution(*Product, TEXT("A"), Rate); G.SetDistribution(*Product, TEXT("B"), Scale); }
			}
			if (Cone)
			{
				G.SetFloat(*N, TEXT("Cone Angle"), S.ConeAngle);
				G.SetFloat(*N, TEXT("Inner Cone Angle"), S.InnerCone);
				if (S.ConeRotationType == ENSM_ConeRotationType::Direction) { G.SetDistribution(*N, TEXT("Cone Axis"), S.ConeDirection); }
				else if (S.ConeRotationType == ENSM_ConeRotationType::Rotation && S.ConeRotation.IsConstant() && S.ConeRotation.Min == S.ConeRotation.Max)
				{
					G.SetVector(*N, TEXT("Cone Axis"), S.ConeRotation.Min.RotateVector(FVector3f::ZAxisVector));
				}
				else { Errors.Add(TEXT("Cone rotation requires a stock constant direction mapping.")); }
				G.SetBool(*N, TEXT("UseConeFalloff"), S.bSpeedFalloffFromConeAxisEnabled);
				if (S.bSpeedFalloffFromConeAxisEnabled) { G.SetFloat(*N, TEXT("Speed Falloff From Cone Axis"), S.SpeedFalloffFromConeAxis); }
				Fields.Append({ TEXT("ConeVelocityDistribution"), TEXT("ConeVelocityScale"), TEXT("ConeAngle"), TEXT("InnerCone"),
					TEXT("ConeRotationType"), TEXT("ConeRotation"), TEXT("ConeDirection"), TEXT("bSpeedFalloffFromConeAxisEnabled"), TEXT("SpeedFalloffFromConeAxis") });
			}
			else
			{
				if (S.PointOrigin.IsConstant()) { G.SetVector(*N, TEXT("Origin Offset"), S.PointOrigin.Min); }
				else { Errors.Add(TEXT("Point origin requires a constant to map to the stock origin offset.")); }
				G.SetEnum(*N, TEXT("Origin Offset Coordinate Space"), Space(S.CoordinateSpace, Errors));
				Fields.Append({ TEXT("PointVelocityDistribution"), TEXT("PointVelocityScale"), TEXT("PointOrigin") });
			}
		}
		// Default local/simulation needs no dormant transform override.
		if (S.CoordinateSpace == ENiagaraCoordinateSpace::World) { G.SetEnum(*N, TEXT("Coordinate Space"), TEXT("World")); }
		ReportModuleAudit(S, Fields, Errors);
	}
	template<typename TDistribution, typename TValue>
	static void ScaledCurve(FGraphBuilder& G, UNiagaraNodeFunctionCall& N, const TCHAR* Input, const TDistribution& Value,
		const FNiagaraParameterBindingWithValue& Multiplier, TValue One, const FNiagaraTypeDefinition& Type,
		const TCHAR* ProductPath, TArray<FString>& Errors)
	{
		if (!Value.IsCurve()) { G.SetDistribution(N, Input, Value); return; }
		const bool Bound = !Multiplier.ResolvedParameter.GetName().IsNone();
		if (!Bound && Multiplier.GetDefaultValueArray().Num() != sizeof(TValue))
		{
			Errors.Add(TEXT("Curve multiplier has invalid typed default data."));
			return;
		}
		if (!Bound && Multiplier.GetDefaultValue<TValue>() == One) { G.SetDistribution(N, Input, Value); return; }
		if (UNiagaraNodeFunctionCall* Product = G.SetDynamic(N, Input, Type, ProductPath))
		{
			G.SetDistribution(*Product, TEXT("A"), Value);
			if (Bound) { G.SetLinked(*Product, TEXT("B"), Multiplier.ResolvedParameter); }
			else
			{
				TDistribution Constant;
				Constant.InitConstant(Multiplier.GetDefaultValue<TValue>());
				G.SetDistribution(*Product, TEXT("B"), Constant);
			}
		}
	}
	static void Material(FGraphBuilder& G, const UNiagaraStatelessModule_DynamicMaterialParameters& S, TArray<FString>& Errors)
	{
		UNiagaraNodeFunctionCall* N = G.AddModule(TEXT("/Niagara/Modules/Update/Material/DynamicMaterialParameters.DynamicMaterialParameters"), Update);
		if (!N) { return; }
		const FNiagaraStatelessDynamicParameterSet* Sets[] = { &S.Parameter0, &S.Parameter1, &S.Parameter2, &S.Parameter3 };
		const bool Enabled[] = { !!S.bParameter0Enabled, !!S.bParameter1Enabled, !!S.bParameter2Enabled, !!S.bParameter3Enabled };
		for (int32 Index = 0; Index < 4; ++Index)
		{
			G.SetEnum(*N, *FString::Printf(TEXT("Write Parameter Index %d"), Index), Enabled[Index] ? TEXT("Float") : TEXT("Off"));
			if (!Enabled[Index]) { continue; }
			const FNiagaraStatelessDynamicParameterSet& Set = *Sets[Index];
			const FNiagaraDistributionFloat* Values[] = { &Set.XChannelDistribution, &Set.YChannelDistribution, &Set.ZChannelDistribution, &Set.WChannelDistribution };
			const bool Channels[] = { !!Set.bXChannelEnabled, !!Set.bYChannelEnabled, !!Set.bZChannelEnabled, !!Set.bWChannelEnabled };
			for (int32 C = 0; C < 4; ++C)
			{
				const FString Input = FString::Printf(TEXT("Index %d Param %d"), Index, C + 1);
				G.SetEditCondition(*N, *Input, Channels[C]);
				if (Channels[C]) { G.SetDistribution(*N, *Input, *Values[C]); }
			}
		}
		ReportModuleAudit(S, { TEXT("Parameter0"), TEXT("Parameter1"), TEXT("Parameter2"), TEXT("Parameter3"),
			TEXT("bParameter0Enabled"), TEXT("bParameter1Enabled"), TEXT("bParameter2Enabled"), TEXT("bParameter3Enabled") }, Errors);
	}
	static int32 Priority(const UNiagaraStatelessModule& M)
	{
		if (M.IsA<UNiagaraStatelessModule_InitialMeshOrientation>()) { return 0; }
		if (M.IsA<UNiagaraStatelessModule_ShapeLocation>()) { return 1; }
		if (M.IsA<UNiagaraStatelessModule_AddVelocity>()) { return 2; }
		if (M.IsA<UNiagaraStatelessModule_GravityForce>()) { return 10; }
		if (M.IsA<UNiagaraStatelessModule_AccelerationForce>()) { return 11; }
		if (M.IsA<UNiagaraStatelessModule_CurlNoiseForce>()) { return 12; }
		if (M.IsA<UNiagaraStatelessModule_Drag>()) { return 13; }
		if (M.IsA<UNiagaraStatelessModule_ScaleColor>()) { return 14; }
		if (M.IsA<UNiagaraStatelessModule_ApplyOwnerScaleToAttributes>()) { return 29; }
		if (M.GetClass()->GetFName() == TEXT("NiagaraStatelessModule_SolveVelocitiesAndForces")) { return 30; }
		if (M.IsA<UNiagaraStatelessModule_ScaleSpriteSizeBySpeed>() || M.IsA<UNiagaraStatelessModule_ScaleMeshSizeBySpeed>()) { return 40; }
		return 20;
	}
	static void Module(FGraphBuilder& G, const UNiagaraStatelessModule& M, TArray<FString>& Errors, TArray<FString>& Warnings)
	{
		TSet<FName> Fields;
		if (const UNiagaraStatelessModule_ShapeLocation* ShapeLocationSource = Cast<UNiagaraStatelessModule_ShapeLocation>(&M)) { Shape(G, *ShapeLocationSource, Errors, Warnings); return; }
		if (const UNiagaraStatelessModule_AddVelocity* AddVelocitySource = Cast<UNiagaraStatelessModule_AddVelocity>(&M)) { Velocity(G, *AddVelocitySource, Errors); return; }
		if (const UNiagaraStatelessModule_DynamicMaterialParameters* DynamicMaterialParametersSource = Cast<UNiagaraStatelessModule_DynamicMaterialParameters>(&M)) { Material(G, *DynamicMaterialParametersSource, Errors); return; }
		if (M.GetClass()->GetFName() == TEXT("NiagaraStatelessModule_SolveVelocitiesAndForces"))
		{
			if (UNiagaraNodeFunctionCall* N = G.AddModule(TEXT("/Niagara/Modules/Solvers/SolveForcesAndVelocity.SolveForcesAndVelocity"), Update)) { G.SetBool(*N, TEXT("Write to Intrinsic Properties"), true); }
		}
		else if (const UNiagaraStatelessModule_GravityForce* GravityForceSource = Cast<UNiagaraStatelessModule_GravityForce>(&M))
		{
			if (UNiagaraNodeFunctionCall* N = G.AddModule(TEXT("/Niagara/Modules/Update/Forces/GravityForce.GravityForce"), Update)) { G.SetDistribution(*N, TEXT("Gravity"), GravityForceSource->GravityDistribution); }
			Fields = { TEXT("GravityDistribution") };
		}
		else if (const UNiagaraStatelessModule_AccelerationForce* AccelerationForceSource = Cast<UNiagaraStatelessModule_AccelerationForce>(&M))
		{
			if (UNiagaraNodeFunctionCall* N = G.AddModule(TEXT("/Niagara/Modules/Update/Forces/AccelerationForce.AccelerationForce"), Update))
			{
				G.SetDistribution(*N, TEXT("Acceleration"), AccelerationForceSource->AccelerationDistribution);
				G.SetEnum(*N, TEXT("Coordinate Space"), Space(AccelerationForceSource->CoordinateSpace, Errors));
			}
			Fields = { TEXT("AccelerationDistribution"), TEXT("CoordinateSpace") };
		}
		else if (const UNiagaraStatelessModule_Drag* DragSource = Cast<UNiagaraStatelessModule_Drag>(&M))
		{
			if (UNiagaraNodeFunctionCall* N = G.AddModule(TEXT("/Niagara/Modules/Update/Forces/Drag.Drag"), Update))
			{
				G.SetDistribution(*N, TEXT("Drag"), DragSource->DragDistribution);
				G.SetBool(*N, TEXT("Ignore Mass"), true);
			}
			Fields = { TEXT("DragDistribution") };
		}
		else if (const UNiagaraStatelessModule_CurlNoiseForce* CurlNoiseForceSource = Cast<UNiagaraStatelessModule_CurlNoiseForce>(&M))
		{
			if (UNiagaraNodeFunctionCall* N = G.AddModule(TEXT("/Niagara/Modules/Update/Forces/V2/CurlNoiseForce.CurlNoiseForce"), Update))
			{
				G.SetFloat(*N, TEXT("Noise Strength"), CurlNoiseForceSource->NoiseStrength);
				G.SetFloat(*N, TEXT("Noise Frequency"), CurlNoiseForceSource->NoiseFrequency);
				if (CurlNoiseForceSource->bBiasNoiseFieldEnabled) { G.SetDistribution(*N, TEXT("Bias Noise Field"), CurlNoiseForceSource->BiasNoiseField); }
			}
			Fields = { TEXT("NoiseStrength"), TEXT("NoiseFrequency"), TEXT("bBiasNoiseFieldEnabled"), TEXT("BiasNoiseField") };
			Warnings.Add(TEXT("Curl Noise is mapped to the stock force module, not Lightweight's positional noise LUT."));
		}
		else if (const UNiagaraStatelessModule_ScaleColor* ScaleColorSource = Cast<UNiagaraStatelessModule_ScaleColor>(&M))
		{
			if (UNiagaraNodeFunctionCall* N = G.AddModule(TEXT("/Niagara/Modules/Update/Color/ScaleColor.ScaleColor"), Update))
			{
				G.SetEnum(*N, TEXT("Scale Mode"), TEXT("RGBA Together"));
				UNiagaraNodeFunctionCall* Convert = G.SetDynamic(*N, TEXT("Scale RGBA"), FNiagaraTypeDefinition::GetVec4Def(), TEXT("/Niagara/DynamicInputs/LinearColor/MakeVector4_FromLinearColor.MakeVector4_FromLinearColor"));
				if (Convert) { G.SetDistribution(*Convert, TEXT("LinearColor"), ScaleColorSource->ScaleDistribution); }
				G.SetLinked(*N, TEXT("Color Value To Scale"), { FNiagaraTypeDefinition::GetColorDef(), TEXT("Particles.Initial.Color") });
			}
			Fields = { TEXT("ScaleDistribution") };
		}
		else if (const UNiagaraStatelessModule_CameraOffset* CameraOffsetSource = Cast<UNiagaraStatelessModule_CameraOffset>(&M))
		{
			if (UNiagaraNodeFunctionCall* N = G.AddModule(TEXT("/Niagara/Modules/Update/Camera/CameraOffset.CameraOffset"), Update)) { G.SetDistribution(*N, TEXT("Camera Offset Amount"), CameraOffsetSource->CameraOffsetDistribution); }
			Fields = { TEXT("CameraOffsetDistribution") };
		}
		else if (const UNiagaraStatelessModule_ScaleSpriteSize* ScaleSpriteSizeSource = Cast<UNiagaraStatelessModule_ScaleSpriteSize>(&M))
		{
			if (UNiagaraNodeFunctionCall* N = G.AddModule(TEXT("/Niagara/Modules/Update/Size/ScaleSpriteSize.ScaleSpriteSize"), Update))
			{
				G.SetEnum(*N, TEXT("Scale Sprite Size Mode"), TEXT("Non-Uniform"));
				ScaledCurve(G, *N, TEXT("Scale Factor"), ScaleSpriteSizeSource->ScaleDistribution, ScaleSpriteSizeSource->ScaleCurveRange,
					FVector2f(1.0f), FNiagaraTypeDefinition::GetVec2Def(), TEXT("/Niagara/DynamicInputs/Multiply/Multiply_Vector2D.Multiply_Vector2D"), Errors);
				G.SetLinked(*N, TEXT("Initial Sprite Size"), { FNiagaraTypeDefinition::GetVec2Def(), TEXT("Particles.Initial.SpriteSize") });
			}
			Fields = { TEXT("ScaleDistribution"), TEXT("ScaleCurveRange") };
		}
		else if (const UNiagaraStatelessModule_ScaleMeshSize* ScaleMeshSizeSource = Cast<UNiagaraStatelessModule_ScaleMeshSize>(&M))
		{
			if (UNiagaraNodeFunctionCall* N = G.AddModule(TEXT("/Niagara/Modules/Update/Size/ScaleMeshSize.ScaleMeshSize"), Update))
			{
				ScaledCurve(G, *N, TEXT("Scale Factor"), ScaleMeshSizeSource->ScaleDistribution, ScaleMeshSizeSource->ScaleCurveRange,
					FVector3f::OneVector, FNiagaraTypeDefinition::GetVec3Def(), TEXT("/Niagara/DynamicInputs/Multiply/Multiply_Vector.Multiply_Vector"), Errors);
				G.SetLinked(*N, TEXT("Initial Mesh Scale"), { FNiagaraTypeDefinition::GetVec3Def(), TEXT("Particles.Initial.Scale") });
			}
			Fields = { TEXT("ScaleDistribution"), TEXT("ScaleCurveRange") };
		}
		else if (const UNiagaraStatelessModule_ScaleRibbonWidth* ScaleRibbonWidthSource = Cast<UNiagaraStatelessModule_ScaleRibbonWidth>(&M))
		{
			if (UNiagaraNodeFunctionCall* N = G.AddModule(TEXT("/Niagara/Modules/Ribbons/ScaleRibbonWidth.ScaleRibbonWidth"), Update))
			{
				ScaledCurve(G, *N, TEXT("Ribbon Width Scale"), ScaleRibbonWidthSource->ScaleDistribution, ScaleRibbonWidthSource->ScaleCurveRange,
					1.0f, FNiagaraTypeDefinition::GetFloatDef(), TEXT("/Niagara/DynamicInputs/Multiply/Multiply_Float.Multiply_Float"), Errors);
			}
			Fields = { TEXT("ScaleDistribution"), TEXT("ScaleCurveRange") };
		}
		else if (const UNiagaraStatelessModule_SpriteRotationRate* SpriteRotationRateSource = Cast<UNiagaraStatelessModule_SpriteRotationRate>(&M))
		{
			if (UNiagaraNodeFunctionCall* N = G.AddModule(TEXT("/Niagara/Modules/Update/Orientation/SpriteRotationRate.SpriteRotationRate"), Update))
			{
				if (!SpriteRotationRateSource->bUseRateScale) { G.SetDistribution(*N, TEXT("Rotation Rate"), SpriteRotationRateSource->RotationRateDistribution); }
				else
				{
					UNiagaraNodeFunctionCall* Product = G.SetDynamic(*N, TEXT("Rotation Rate"), FNiagaraTypeDefinition::GetFloatDef(), TEXT("/Niagara/DynamicInputs/Multiply/Multiply_Float.Multiply_Float"));
					if (Product)
					{
						G.SetDistribution(*Product, TEXT("A"), SpriteRotationRateSource->RotationRateDistribution);
						FNiagaraDistributionFloat Curve;
						static_cast<FNiagaraDistributionBase&>(Curve) = SpriteRotationRateSource->RateScaleDistribution;
						Curve.Values = SpriteRotationRateSource->RateScaleDistribution.Values;
						Curve.ValuesTimeRange = SpriteRotationRateSource->RateScaleDistribution.ValuesTimeRange;
						if (Curve.ChannelCurves.Num() != 1 || Curve.ChannelCurves[0].GetNumKeys() == 0) { Errors.Add(TEXT("Sprite rotation rate requires the authored rate curve, not an accumulated LUT.")); }
						else { G.SetDistribution(*Product, TEXT("B"), Curve); }
					}
				}
			}
			Fields = { TEXT("RotationRateDistribution"), TEXT("bUseRateScale"), TEXT("RateScaleDistribution") };
		}
		else if (const UNiagaraStatelessModule_InitialMeshOrientation* InitialMeshOrientationSource = Cast<UNiagaraStatelessModule_InitialMeshOrientation>(&M))
		{
			if (InitialMeshOrientationSource->MeshOrientationMode != ENSMInitialMeshOrientationMode::None &&
				InitialMeshOrientationSource->MeshOrientationMode != ENSMInitialMeshOrientationMode::Random &&
				InitialMeshOrientationSource->MeshOrientationMode != ENSMInitialMeshOrientationMode::OrientToAxis)
			{
				Errors.Add(TEXT("Initial Mesh Orientation has an unknown mode."));
				return;
			}
			if (UNiagaraNodeFunctionCall* N = G.AddModule(TEXT("/Niagara/Modules/Spawn/Orientation/V3/InitialMeshOrientation.InitialMeshOrientation"), Spawn))
			{
				G.SetEnum(*N, TEXT("Mesh Orientation Mode"), InitialMeshOrientationSource->MeshOrientationMode == ENSMInitialMeshOrientationMode::Random ? TEXT("Random") :
					InitialMeshOrientationSource->MeshOrientationMode == ENSMInitialMeshOrientationMode::OrientToAxis ? TEXT("Orient to Vector") : TEXT("None"));
				if (InitialMeshOrientationSource->MeshOrientationMode != ENSMInitialMeshOrientationMode::Random) { G.SetDistribution(*N, TEXT("Rotation"), InitialMeshOrientationSource->Rotation); }
				if (InitialMeshOrientationSource->MeshOrientationMode == ENSMInitialMeshOrientationMode::OrientToAxis)
				{
					G.SetDistribution(*N, TEXT("Orientation Vector"), InitialMeshOrientationSource->OrientationVector);
					G.SetDistribution(*N, TEXT("Mesh Axis To Orient"), InitialMeshOrientationSource->MeshAxisToOrient);
				}
			}
			Fields = { TEXT("MeshOrientationMode"), TEXT("Rotation"), TEXT("OrientationVector"), TEXT("MeshAxisToOrient") };
		}
		else if (const UNiagaraStatelessModule_MeshRotationRate* MeshRotationRateSource = Cast<UNiagaraStatelessModule_MeshRotationRate>(&M))
		{
			if (UNiagaraNodeFunctionCall* N = G.AddModule(TEXT("/Niagara/Modules/Update/Orientation/MeshRotationRate.MeshRotationRate"), Update))
			{
				G.SetFloat(*N, TEXT("Rotation Rate"), 1);
				const TCHAR* Names[] = { TEXT("Roll"), TEXT("Pitch"), TEXT("Yaw") };
				for (int32 I = 0; I < 3; ++I)
				{
					const FNiagaraDistributionRangeVector3& Rate = MeshRotationRateSource->RotationRateDistribution;
					UNiagaraNodeFunctionCall* RateNode = N;
					const TCHAR* RateInput = Names[I];
					if (MeshRotationRateSource->bUseRateScale)
					{
						const FNiagaraDistributionCurveVector3& Curve = MeshRotationRateSource->RateScaleDistribution;
						const int32 CurveIndex = Curve.Mode == ENiagaraDistributionMode::UniformCurve ? 0 : I;
						if (!Curve.IsCurve() || !Curve.ChannelCurves.IsValidIndex(CurveIndex) || Curve.ChannelCurves[CurveIndex].GetNumKeys() == 0)
						{
							Errors.Add(TEXT("Mesh rotation requires authored per-axis rate curves, not an accumulated LUT."));
							continue;
						}
						RateNode = G.SetDynamic(*N, Names[I], FNiagaraTypeDefinition::GetFloatDef(), TEXT("/Niagara/DynamicInputs/Multiply/Multiply_Float.Multiply_Float"));
						RateInput = TEXT("A");
						if (!RateNode) { continue; }
						FNiagaraDistributionFloat AxisCurve;
						AxisCurve.Mode = ENiagaraDistributionMode::UniformCurve;
						AxisCurve.ChannelCurves = { Curve.ChannelCurves[CurveIndex] };
						AxisCurve.ValuesTimeRange = Curve.ValuesTimeRange;
						AxisCurve.Values = { Curve.ChannelCurves[CurveIndex].Eval(Curve.ValuesTimeRange.X), Curve.ChannelCurves[CurveIndex].Eval(Curve.ValuesTimeRange.Y) };
						G.SetDistribution(*RateNode, TEXT("B"), AxisCurve);
					}
					if (Rate.IsBinding())
					{
						UNiagaraNodeFunctionCall* Axis = G.SetDynamic(*RateNode, RateInput, FNiagaraTypeDefinition::GetFloatDef(), TEXT("/Niagara/DynamicInputs/TypeConversions/MakeFloatFromVector.MakeFloatFromVector"));
						if (Axis) { G.SetEnum(*Axis, TEXT("Channel"), I == 0 ? TEXT("X") : I == 1 ? TEXT("Y") : TEXT("Z")); G.SetDistribution(*Axis, TEXT("Vector"), Rate); }
					}
					else
					{
						FNiagaraDistributionRangeFloat Axis;
						static_cast<FNiagaraDistributionBase&>(Axis) = Rate;
						Axis.Min = Rate.Min[I]; Axis.Max = Rate.Max[I];
						G.SetDistribution(*RateNode, RateInput, Axis);
					}
				}
			}
			Fields = { TEXT("RotationRateDistribution"), TEXT("bUseRateScale"), TEXT("RateScaleDistribution") };
		}
		else if (const UNiagaraStatelessModule_SpriteFacingAndAlignment* SpriteFacingAndAlignmentSource = Cast<UNiagaraStatelessModule_SpriteFacingAndAlignment>(&M))
		{
			if (UNiagaraNodeFunctionCall* N = G.AddModule(TEXT("/Niagara/Modules/Update/Renderers/Sprite/SpriteFacingAndAlignment.SpriteFacingAndAlignment"), Update))
			{
				G.SetEditCondition(*N, TEXT("Sprite Facing"), SpriteFacingAndAlignmentSource->bSpriteFacingEnabled);
				G.SetEditCondition(*N, TEXT("Sprite Alignment"), SpriteFacingAndAlignmentSource->bSpriteAlignmentEnabled);
				if (SpriteFacingAndAlignmentSource->bSpriteFacingEnabled) { G.SetDistribution(*N, TEXT("Sprite Facing"), SpriteFacingAndAlignmentSource->SpriteFacing); }
				if (SpriteFacingAndAlignmentSource->bSpriteAlignmentEnabled) { G.SetDistribution(*N, TEXT("Sprite Alignment"), SpriteFacingAndAlignmentSource->SpriteAlignment); }
			}
			Fields = { TEXT("bSpriteFacingEnabled"), TEXT("bSpriteAlignmentEnabled"), TEXT("SpriteFacing"), TEXT("SpriteAlignment") };
		}
		else if (const UNiagaraStatelessModule_LightAttributes* LightAttributesSource = Cast<UNiagaraStatelessModule_LightAttributes>(&M))
		{
			if (UNiagaraNodeFunctionCall* N = G.AddModule(TEXT("/Niagara/Modules/Light/Light_Attributes.Light_Attributes"), Update))
			{
				const bool Flags[] = { !!LightAttributesSource->bApplyRadius, !!LightAttributesSource->bApplyFalloffExponent, !!LightAttributesSource->bApplyDiffuseScale, !!LightAttributesSource->bApplySpecularScale, !!LightAttributesSource->bApplyVolumetricScattering };
				const TCHAR* Names[] = { TEXT("Light Radius"), TEXT("Light Exponent"), TEXT("Light Diffuse Scale"), TEXT("Light Specular Scale"), TEXT("Light Volumetric Scattering") };
				const TCHAR* Modes[] = { TEXT("Radius"), TEXT("Falloff Exponent"), TEXT("Diffuse Scale"), TEXT("Specular Scale"), TEXT("Volumetric Scattering") };
				const FNiagaraDistributionFloat* Values[] = { &LightAttributesSource->Radius, &LightAttributesSource->FalloffExponent, &LightAttributesSource->DiffuseScale, &LightAttributesSource->SpecularScale, &LightAttributesSource->VolumetricScattering };
				for (int32 I = 0; I < 5; ++I)
				{
					G.SetEnum(*N, Modes[I], Flags[I] ? TEXT("Apply") : TEXT("Unset"));
					if (Flags[I]) { G.SetDistribution(*N, Names[I], *Values[I]); }
				}
			}
			Fields = { TEXT("bApplyRadius"), TEXT("bApplyFalloffExponent"), TEXT("bApplyDiffuseScale"), TEXT("bApplySpecularScale"), TEXT("bApplyVolumetricScattering"),
				TEXT("Radius"), TEXT("FalloffExponent"), TEXT("DiffuseScale"), TEXT("SpecularScale"), TEXT("VolumetricScattering") };
		}
		else if (const UNiagaraStatelessModule_ScaleSpriteSizeBySpeed* ScaleSpriteSizeBySpeedSource = Cast<UNiagaraStatelessModule_ScaleSpriteSizeBySpeed>(&M))
		{
			if (UNiagaraNodeFunctionCall* N = G.AddModule(TEXT("/Niagara/Modules/Update/Size/ScaleSpriteSizeBySpeed.ScaleSpriteSizeBySpeed"), Update))
			{
				G.SetDistribution(*N, TEXT("Velocity Threshold"), ScaleSpriteSizeBySpeedSource->VelocityThreshold);
				G.SetDistribution(*N, TEXT("Min Scale Factor"), ScaleSpriteSizeBySpeedSource->MinScaleFactor);
				G.SetDistribution(*N, TEXT("Max Scale Factor"), ScaleSpriteSizeBySpeedSource->MaxScaleFactor);
				G.SetBool(*N, TEXT("Sample Scale Factor By Curve"), ScaleSpriteSizeBySpeedSource->bSampleScaleFactorByCurve);
				if (ScaleSpriteSizeBySpeedSource->bSampleScaleFactorByCurve) { G.SetCurveData(*N, TEXT("Scale Factor Curve"), ScaleSpriteSizeBySpeedSource->SampleFactorCurve); }
			}
			Fields = { TEXT("VelocityThreshold"), TEXT("MinScaleFactor"), TEXT("MaxScaleFactor"), TEXT("bSampleScaleFactorByCurve"), TEXT("SampleFactorCurve") };
		}
		else if (const UNiagaraStatelessModule_ScaleMeshSizeBySpeed* ScaleMeshSizeBySpeedSource = Cast<UNiagaraStatelessModule_ScaleMeshSizeBySpeed>(&M))
		{
			if (UNiagaraNodeFunctionCall* N = G.AddModule(TEXT("/Niagara/Modules/Update/Size/ScaleMeshSizeBySpeed.ScaleMeshSizeBySpeed"), Update))
			{
				G.SetDistribution(*N, TEXT("Speed Threshold"), ScaleMeshSizeBySpeedSource->VelocityThreshold);
				G.SetDistribution(*N, TEXT("Min Scale Factor"), ScaleMeshSizeBySpeedSource->MinScaleFactor);
				G.SetDistribution(*N, TEXT("Max Scale Factor"), ScaleMeshSizeBySpeedSource->MaxScaleFactor);
				G.SetBool(*N, TEXT("Sample Scale Factor By Curve"), ScaleMeshSizeBySpeedSource->bSampleScaleFactorByCurve);
				if (ScaleMeshSizeBySpeedSource->bSampleScaleFactorByCurve) { G.SetCurveData(*N, TEXT("Scale Factor Curve"), ScaleMeshSizeBySpeedSource->SampleFactorCurve); }
			}
			Fields = { TEXT("VelocityThreshold"), TEXT("MinScaleFactor"), TEXT("MaxScaleFactor"), TEXT("bSampleScaleFactorByCurve"), TEXT("SampleFactorCurve") };
		}
		else if (const UNiagaraStatelessModule_ApplyOwnerScaleToAttributes* OwnerSource = Cast<UNiagaraStatelessModule_ApplyOwnerScaleToAttributes>(&M))
		{
			const FNiagaraStatelessSystemScaleBuildData& S = OwnerSource->SystemScaleData;
			if (S.bScaleInitialDecalSize || S.bScaleInitialLightRadius)
			{
				Errors.Add(TEXT("Apply Owner Scale: stock module has no decal-size/light-radius controls; no helper rows will be generated."));
			}
			if (UNiagaraNodeFunctionCall* N = G.AddModule(TEXT("/Niagara/Modules/Update/Utility/ApplyOwnerScaleToAttributes.ApplyOwnerScaleToAttributes"), Update))
			{
				G.SetBool(*N, TEXT("Scale Initial Velocity"), S.bScaleInitialVelocity);
				G.SetBool(*N, TEXT("Scale Forces"), S.bScaleForces);
				G.SetBool(*N, TEXT("Scale Initial Sprite Size"), S.bScaleInitialSpriteSize);
				G.SetBool(*N, TEXT("Scale Ribbon Width"), S.bScaleInitialRibbonWidth);
				G.SetBool(*N, TEXT("Scale Camera Offset"), S.bScaleCameraOffset);
				G.SetBool(*N, TEXT("Scale Initial Mesh Scale"), false);
				G.SetBool(*N, TEXT("Scale Drag"), false);
				if (S.bScaleInitialVelocity) { G.SetVector(*N, TEXT("Initial Velocity Scale Amount"), S.ScaleInitialVelocityScaleAmount); }
				if (S.bScaleForces)
				{
					G.SetVector(*N, TEXT("Forces Scale Amount"), S.ScaleForcesScaleAmount);
					G.SetBool(*N, TEXT("Inverse Force Scaling"), S.bScaleForcesInverseScaling);
				}
				if (S.bScaleCameraOffset) { G.SetFloat(*N, TEXT("Camera Offset Scale Amount"), S.ScaleCameraOffsetAmount); }
				if (S.bScaleInitialSpriteSize)
				{
					G.SetFloat(*N, TEXT("Sprite Size Scale Amount"), S.ScaleInitialSpriteSizeScaleAmount);
					G.SetBool(*N, TEXT("Scale Sprite Size by Single Axis"), S.bScaleInitialSpriteSizeBySingleAxis);
					if (S.bScaleInitialSpriteSizeBySingleAxis) { G.SetEnum(*N, TEXT("Sprite Size Scaling Axis"), S.ScaleInitialSpriteSizeAxis == ENiagaraOrientationAxis::XAxis ? TEXT("X Axis") : S.ScaleInitialSpriteSizeAxis == ENiagaraOrientationAxis::YAxis ? TEXT("Y Axis") : TEXT("Z Axis")); }
				}
				if (S.bScaleInitialRibbonWidth)
				{
					G.SetFloat(*N, TEXT("Ribbon Width Scale Amount"), S.ScaleInitialRibbonWidthScaleAmount);
					G.SetBool(*N, TEXT("Scale Ribbon Width by Single Axis"), S.bScaleInitialRibbonWidthBySingleAxis);
					if (S.bScaleInitialRibbonWidthBySingleAxis) { G.SetEnum(*N, TEXT("Ribbon Width Scaling Axis"), S.ScaleInitialRibbonWidthScalingAxis == ENiagaraOrientationAxis::XAxis ? TEXT("X Axis") : S.ScaleInitialRibbonWidthScalingAxis == ENiagaraOrientationAxis::YAxis ? TEXT("Y Axis") : TEXT("Z Axis")); }
				}
			}
			Fields = { TEXT("SystemScaleData") };
		}
		else if (const UNiagaraStatelessModule_SubUVAnimation* SubUVSource = Cast<UNiagaraStatelessModule_SubUVAnimation>(&M))
		{
			if (SubUVSource->NumFrames < 1) { Errors.Add(TEXT("SubUV Animation requires at least one frame.")); }
			if (SubUVSource->AnimationMode != ENSMSubUVAnimation_Mode::DirectSet && SubUVSource->AnimationMode != ENSMSubUVAnimation_Mode::Linear &&
				SubUVSource->AnimationMode != ENSMSubUVAnimation_Mode::Random && SubUVSource->AnimationMode != ENSMSubUVAnimation_Mode::InfiniteLoop)
			{
				Errors.Add(TEXT("SubUV Animation has an unknown mode."));
				return;
			}
			if (UNiagaraNodeFunctionCall* N = G.AddModule(TEXT("/Niagara/Modules/Update/SubUV/V2/SubUVAnimation.SubUVAnimation"), Update))
			{
				G.SetEnum(*N, TEXT("Define SubUV Setup Manually"), TEXT("Manual"));
				G.SetVector2(*N, TEXT("Manual SubImage Size"), FVector2f(float(SubUVSource->NumFrames), 1));
				G.SetEnum(*N, TEXT("SubUV Animation Mode"), SubUVSource->AnimationMode == ENSMSubUVAnimation_Mode::DirectSet ? TEXT("Direct Index") :
					SubUVSource->AnimationMode == ENSMSubUVAnimation_Mode::InfiniteLoop ? TEXT("Infinite Loop") :
					SubUVSource->AnimationMode == ENSMSubUVAnimation_Mode::Random ? TEXT("Random") : TEXT("Linear"));
				if (SubUVSource->AnimationMode == ENSMSubUVAnimation_Mode::DirectSet)
				{
					if (!SubUVSource->FrameIndex.IsConstant() || SubUVSource->FrameIndex.Min != SubUVSource->FrameIndex.Max) { Errors.Add(TEXT("SubUV direct frame index requires a well-formed constant stock float mapping.")); }
					else { G.SetFloat(*N, TEXT("Direct Frame Index"), float(SubUVSource->FrameIndex.Min)); }
				}
				else
				{
					G.SetEditCondition(*N, TEXT("Start Frame Range Override"), SubUVSource->bStartFrameRangeOverride_Enabled);
					G.SetEditCondition(*N, TEXT("End Frame Range Override"), SubUVSource->bEndFrameRangeOverride_Enabled);
					if (SubUVSource->bStartFrameRangeOverride_Enabled) { G.SetInt(*N, TEXT("Start Frame Range Override"), SubUVSource->StartFrameRangeOverride); }
					if (SubUVSource->bEndFrameRangeOverride_Enabled) { G.SetInt(*N, TEXT("End Frame Range Override"), SubUVSource->EndFrameRangeOverride); }
					if (SubUVSource->AnimationMode == ENSMSubUVAnimation_Mode::InfiniteLoop)
					{
						G.SetEnum(*N, TEXT("Playback Mode"), TEXT("Loops Per Second"));
						G.SetFloat(*N, TEXT("Play Rate"), SubUVSource->LoopsPerSecond);
					}
					if (SubUVSource->AnimationMode == ENSMSubUVAnimation_Mode::Random) { G.SetFloat(*N, TEXT("Random Change Interval"), SubUVSource->RandomChangeInterval); }
				}
			}
			Fields = { TEXT("NumFrames"), TEXT("FrameIndex"), TEXT("AnimationMode"), TEXT("LoopsPerSecond"), TEXT("RandomChangeInterval"),
				TEXT("bStartFrameRangeOverride_Enabled"), TEXT("bEndFrameRangeOverride_Enabled"), TEXT("StartFrameRangeOverride"), TEXT("EndFrameRangeOverride") };
		}
		else if (const UNiagaraStatelessModule_DecalAttributes* DecalSource = Cast<UNiagaraStatelessModule_DecalAttributes>(&M))
		{
			if (UNiagaraNodeFunctionCall* N = G.AddModule(TEXT("/Niagara/Modules/Decal/Decal_Attributes.Decal_Attributes"), Update))
			{
				G.SetEnum(*N, TEXT("Size"), DecalSource->bApplySize ? TEXT("Apply") : TEXT("Unset"));
				G.SetEnum(*N, TEXT("Fade"), DecalSource->bApplyFade ? TEXT("Apply") : TEXT("Unset"));
				G.SetEnum(*N, TEXT("Orientation"), DecalSource->bApplyOrientation ? TEXT("Apply") : TEXT("Unset"));
				if (DecalSource->bApplySize) { G.SetDistribution(*N, TEXT("Decal Size"), DecalSource->Size); }
				if (DecalSource->bApplyFade) { G.SetDistribution(*N, TEXT("Decal Fade"), DecalSource->Fade); }
				if (DecalSource->bApplyOrientation)
				{
					if (!DecalSource->Orientation.IsConstant() || DecalSource->Orientation.Values.IsEmpty()) { Errors.Add(TEXT("Decal orientation currently requires a constant stock facing/alignment mapping.")); }
					else
					{
						const FVector3f Euler = DecalSource->Orientation.Values[0];
						const FQuat4f Q = FRotator3f(Euler.X, Euler.Y, Euler.Z).Quaternion();
						G.SetEnum(*N, TEXT("Decal Facing Mode"), TEXT("Vector"));
						G.SetVector(*N, TEXT("Decal Facing"), Q.GetAxisX());
						G.SetBool(*N, TEXT("Set Alignment"), true);
						G.SetVector(*N, TEXT("Decal Alignment"), Q.GetAxisZ());
						G.SetEnum(*N, TEXT("Facing Coordinate Space"), Space(DecalSource->OrientationCoordinateSpace, Errors));
						G.SetEnum(*N, TEXT("Alignment Coordinate Space"), Space(DecalSource->OrientationCoordinateSpace, Errors));
					}
				}
			}
			Fields = { TEXT("bApplyOrientation"), TEXT("bApplySize"), TEXT("bApplyFade"), TEXT("Orientation"), TEXT("Size"), TEXT("Fade"), TEXT("OrientationCoordinateSpace") };
		}
		else
		{
			Errors.Add(M.GetClass()->GetName() + TEXT(": no validated stock-module mapping is implemented. Conversion was cancelled without generating helper rows."));
			return;
		}
		ReportModuleAudit(M, Fields, Errors);
	}
}

namespace NiagaraStandardConversion
{
int32 BuildStandardModules(FGraphBuilder& Graph, UNiagaraStatelessEmitter& Source, TArray<FString>& Errors, TArray<FString>& Warnings)
{
	using namespace Mappings;
	Lifecycle(Graph, Source.GetEmitterState(), Errors, Warnings);
	Spawning(Graph, Source, Errors, Warnings);
	TArray<const UNiagaraStatelessModule*> Modules;
	TSet<UClass*> Classes;
	const UNiagaraStatelessModule_InitializeParticle* Initializer = nullptr;
	int32 Converted = 0;
	for (const UNiagaraStatelessModule* M : Source.GetModules())
	{
		if (!M || !M->IsModuleEnabled()) { continue; }
		if (Classes.Contains(M->GetClass())) { Errors.Add(TEXT("Duplicate enabled module class: ") + M->GetClass()->GetName()); }
		Classes.Add(M->GetClass());
		if (const UNiagaraStatelessModule_InitializeParticle* Init = Cast<UNiagaraStatelessModule_InitializeParticle>(M)) { Initializer = Init; }
		else if (!M->IsA<UNiagaraStatelessModule_MeshIndex>()) { Modules.Add(M); }
		++Converted;
	}
	if (!Initializer) { Errors.Add(TEXT("Exactly one enabled Initialize Particle module is required.")); return 0; }
	Initialize(Graph, Source, *Initializer, Errors);
	Modules.StableSort([](const UNiagaraStatelessModule& A, const UNiagaraStatelessModule& B) { return Priority(A) < Priority(B); });
	for (const UNiagaraStatelessModule* M : Modules) { Module(Graph, *M, Errors, Warnings); }
	Graph.ValidateStandardStack();
	return Converted;
}
}
