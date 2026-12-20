// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Stateless/CascadeConvStatelessEmitterBuilder.h"

#include "Stateless/CascadeConvDistToStateless.h"
#include "Conversion/CascadeNiagaraDistributions.h"
#include "Conversion/CascadeNiagaraUtils.h"
#include "Converters/Modules/CascadeShapeLocationShared.h"
#include "Converters/Renderers/CascadeRendererHelpers.h"

#include "NiagaraMessages.h"
#include "NiagaraSpriteRendererProperties.h"
#include "NiagaraSystemEmitterState.h"
#include "Materials/MaterialInterface.h"
#include "NiagaraLightRendererProperties.h"
#include "NiagaraMeshRendererProperties.h"
#include "NiagaraSpriteRendererProperties.h"
#include "Stateless/NiagaraStatelessEmitter.h"
#include "Stateless/NiagaraStatelessSpawnInfo.h"
#include "Stateless/Modules/NiagaraStatelessModule_AccelerationForce.h"
#include "Stateless/Modules/NiagaraStatelessModule_AddVelocity.h"
#include "Stateless/Modules/NiagaraStatelessModule_CameraOffset.h"
#include "Stateless/Modules/NiagaraStatelessModule_Drag.h"
#include "Stateless/Modules/NiagaraStatelessModule_DynamicMaterialParameters.h"
#include "Stateless/Modules/NiagaraStatelessModule_InitializeParticle.h"
#include "Stateless/Modules/NiagaraStatelessModule_InitialMeshOrientation.h"
#include "Stateless/Modules/NiagaraStatelessModule_LightAttributes.h"
#include "Stateless/Modules/NiagaraStatelessModule_MeshRotationRate.h"
#include "Stateless/Modules/NiagaraStatelessModule_ScaleColor.h"
#include "Stateless/Modules/NiagaraStatelessModule_ScaleMeshSize.h"
#include "Stateless/Modules/NiagaraStatelessModule_ScaleSpriteSize.h"
#include "Stateless/Modules/NiagaraStatelessModule_ShapeLocation.h"
#include "Stateless/Modules/NiagaraStatelessModule_SpriteFacingAndAlignment.h"
#include "Stateless/Modules/NiagaraStatelessModule_SpriteRotationRate.h"
#include "Stateless/Modules/NiagaraStatelessModule_SubUVAnimation.h"

#include "Particles/ParticleEmitter.h"
#include "Particles/ParticleLODLevel.h"
#include "Particles/ParticleModule.h"
#include "Particles/ParticleModuleRequired.h"
#include "Particles/ParticleSystem.h"
#include "Particles/Acceleration/ParticleModuleAcceleration.h"
#include "Particles/Acceleration/ParticleModuleAccelerationConstant.h"
#include "Particles/Acceleration/ParticleModuleAccelerationDrag.h"
#include "Particles/Acceleration/ParticleModuleAccelerationOverLifetime.h"
#include "Particles/Camera/ParticleModuleCameraOffset.h"
#include "Particles/Color/ParticleModuleColor.h"
#include "Particles/Color/ParticleModuleColorOverLife.h"
#include "Particles/Color/ParticleModuleColorScaleOverLife.h"
#include "Particles/Lifetime/ParticleModuleLifetime.h"
#include "Particles/Light/ParticleModuleLight.h"
#include "Particles/Location/ParticleModuleLocation.h"
#include "Particles/Location/ParticleModuleLocationPrimitiveCylinder.h"
#include "Particles/Location/ParticleModuleLocationPrimitiveSphere.h"
#include "Particles/Material/ParticleModuleMeshMaterial.h"
#include "Particles/Orientation/ParticleModuleOrientationAxisLock.h"
#include "Particles/Parameter/ParticleModuleParameterDynamic.h"
#include "Particles/Rotation/ParticleModuleMeshRotation.h"
#include "Particles/Rotation/ParticleModuleRotation.h"
#include "Particles/RotationRate/ParticleModuleMeshRotationRate.h"
#include "Particles/RotationRate/ParticleModuleMeshRotationRateMultiplyLife.h"
#include "Particles/RotationRate/ParticleModuleRotationRate.h"
#include "Particles/Size/ParticleModuleSize.h"
#include "Particles/Size/ParticleModuleSizeMultiplyLife.h"
#include "Particles/Size/ParticleModuleSizeScale.h"
#include "Particles/Spawn/ParticleModuleSpawn.h"
#include "Particles/SubUV/ParticleModuleSubUV.h"
#include "Particles/TypeData/ParticleModuleTypeDataBase.h"
#include "Particles/TypeData/ParticleModuleTypeDataGpu.h"
#include "Particles/TypeData/ParticleModuleTypeDataMesh.h"
#include "Particles/Velocity/ParticleModuleVelocity.h"
#include "Particles/Velocity/ParticleModuleVelocityCone.h"

namespace
{
	using FLogFn = TFunctionRef<void(const FString&, ENiagaraMessageSeverity)>;

	// Enable and return a stateless module of the given type from the emitter's fixed template set (nullptr if absent).
	template<typename TModule>
	TModule* EnableStatelessModule(UNiagaraStatelessEmitter* StatelessEmitter)
	{
		TModule* Module = const_cast<TModule*>(StatelessEmitter->GetModule<TModule>());
		if (Module != nullptr)
		{
			Module->SetIsModuleEnabled(true);
		}
		return Module;
	}

	// Enable a single-instance stateless module. Returns nullptr (and logs the conflict) if it is already enabled — i.e.
	// a second Cascade module maps to the same single stateless module and would clobber the first. First one wins.
	template<typename TModule>
	TModule* EnableSingleUseModule(UNiagaraStatelessEmitter* StatelessEmitter, const TCHAR* ConflictMessage, TFunctionRef<void(const FString&, ENiagaraMessageSeverity)> Log)
	{
		TModule* Module = const_cast<TModule*>(StatelessEmitter->GetModule<TModule>());
		if (Module == nullptr)
		{
			return nullptr;
		}
		if (Module->IsModuleEnabled())
		{
			Log(ConflictMessage, ENiagaraMessageSeverity::Warning);
			return nullptr;
		}
		Module->SetIsModuleEnabled(true);
		return Module;
	}

	// Add an euler-degrees rotation onto the (single) Initial Mesh Orientation module, enabling it on first use. Cascade
	// composes the mesh type-data's baked RollPitchYaw with any Mesh Rotation module, so these accumulate additively here.
	void AddMeshOrientationDegrees(UNiagaraStatelessEmitter* StatelessEmitter, const FNiagaraDistributionRangeVector3& DeltaDegrees)
	{
		UNiagaraStatelessModule_InitialMeshOrientation* MeshOrientation = const_cast<UNiagaraStatelessModule_InitialMeshOrientation*>(StatelessEmitter->GetModule<UNiagaraStatelessModule_InitialMeshOrientation>());
		if (MeshOrientation == nullptr)
		{
			return;
		}
		if (!MeshOrientation->IsModuleEnabled())
		{
			MeshOrientation->SetIsModuleEnabled(true);
			MeshOrientation->MeshOrientationMode = ENSMInitialMeshOrientationMode::None;
			MeshOrientation->Rotation.InitConstant(FVector3f::ZeroVector);
		}
		MeshOrientation->Rotation.Min += DeltaDegrees.Min;
		MeshOrientation->Rotation.Max += DeltaDegrees.Max;
		MeshOrientation->Rotation.Mode = MeshOrientation->Rotation.Min.Equals(MeshOrientation->Rotation.Max) ? ENiagaraDistributionMode::NonUniformConstant : ENiagaraDistributionMode::NonUniformRange;
	}

	// Map the Cascade emitter duration/loop settings onto the stateless emitter's life-cycle state.
	void ConfigureEmitterState(UNiagaraStatelessEmitter* StatelessEmitter, UParticleModuleRequired* Required, FLogFn Log)
	{
		if (Required == nullptr)
		{
			return;
		}

		FNiagaraEmitterStateData State = StatelessEmitter->GetEmitterState();

		const int32 Loops = Required->EmitterLoops;
		const float Duration = Required->EmitterDuration;
		if (Loops <= 0)
		{
			State.LoopBehavior = ENiagaraLoopBehavior::Infinite;
		}
		else if (Loops == 1)
		{
			State.LoopBehavior = ENiagaraLoopBehavior::Once;
			State.LoopDurationMode = ENiagaraLoopDurationMode::Fixed;
		}
		else
		{
			State.LoopBehavior = ENiagaraLoopBehavior::Multiple;
			State.LoopCount = Loops;
		}

		if (Required->bEmitterDurationUseRange)
		{
			State.LoopDuration.InitRange(Required->EmitterDurationLow, Required->EmitterDuration);
		}
		else if (Duration > 0.0f)
		{
			State.LoopDuration.InitConstant(Duration);
		}

		// Recalculate the (ranged) duration each loop, matching Cascade's per-loop duration reroll.
		State.bRecalculateDurationEachLoop = Required->bDurationRecalcEachLoop;

		// Loop delay: Cascade EmitterDelay plus the system's delay -> stateless LoopDelay, enabled only when there's an actual delay.
		const UParticleSystem* CascadeSystem = Required->GetTypedOuter<UParticleSystem>();
		const bool bRandomSystemDelay = CascadeConv::Utils::HasRandomSystemDelay(CascadeSystem);
		const float SystemDelayA = CascadeSystem == nullptr ? 0.0f : bRandomSystemDelay ? CascadeSystem->DelayLow : CascadeSystem->Delay;
		const float SystemDelayB = CascadeSystem != nullptr ? CascadeSystem->Delay : 0.0f;
		if (bRandomSystemDelay)
		{
			Log(TEXT("The system's ranged delay is drawn per lightweight emitter, so it no longer matches the other emitters' delay."), ENiagaraMessageSeverity::Warning);
		}
		// Cascade interpolates each range from its low to its high value, which may be the smaller one.
		const float EmitterDelayA = Required->bEmitterDelayUseRange ? Required->EmitterDelayLow : Required->EmitterDelay;
		const float DelayLow = FMath::Min(EmitterDelayA, Required->EmitterDelay) + FMath::Min(SystemDelayA, SystemDelayB);
		const float DelayHigh = FMath::Max(EmitterDelayA, Required->EmitterDelay) + FMath::Max(SystemDelayA, SystemDelayB);
		if (Required->bEmitterDelayUseRange || bRandomSystemDelay)
		{
			State.bLoopDelayEnabled = true;
			State.LoopDelay.InitRange(DelayLow, DelayHigh);
			State.bDelayFirstLoopOnly = Required->bDelayFirstLoopOnly;
		}
		else if (DelayHigh > 0.0f)
		{
			State.bLoopDelayEnabled = true;
			State.LoopDelay.InitConstant(DelayHigh);
			State.bDelayFirstLoopOnly = Required->bDelayFirstLoopOnly;
		}

		StatelessEmitter->SetEmitterState(State);
	}

	void SetSpawnInfoRate(FNiagaraStatelessSpawnInfo& Info, float RateMin, float RateMax)
	{
		Info.Type = ENiagaraStatelessSpawnInfoType::Rate;
		if (FMath::IsNearlyEqual(RateMin, RateMax))
		{
			Info.Rate.InitConstant(RateMin);
		}
		else
		{
			Info.Rate.InitRange(RateMin, RateMax);
		}
		Info.bEnabled = true;
	}

	void SetSpawnInfoBurst(FNiagaraStatelessSpawnInfo& Info, int32 CountLow, int32 Count, float Time)
	{
		Info.Type = ENiagaraStatelessSpawnInfoType::Burst;
		Info.SpawnTime.InitConstant(Time);
		if (CountLow >= 0 && CountLow != Count)
		{
			// FNiagaraDistributionRangeInt has no InitRange; set the range fields directly.
			Info.Amount.Mode = ENiagaraDistributionMode::UniformRange;
			Info.Amount.Min = FMath::Min(CountLow, Count);
			Info.Amount.Max = FMath::Max(CountLow, Count);
		}
		else
		{
			Info.Amount.InitConstant(Count);
		}
		Info.bEnabled = true;
	}

	// Rebuild the emitter's spawn infos from the Cascade spawn module (rate + bursts), reusing the existing spawn-info
	// slots so their SourceIds stay stable.
	void ConfigureSpawn(UNiagaraStatelessEmitter* StatelessEmitter, UParticleModuleSpawn* SpawnModule, FLogFn Log)
	{
		if (SpawnModule == nullptr)
		{
			Log(TEXT("Cascade emitter has no Spawn module; the stateless emitter keeps its default single-particle burst."), ENiagaraMessageSeverity::Warning);
			return;
		}

		// Collect the spawn infos to apply, then map them onto the emitter's slots.
		TArray<TFunction<void(FNiagaraStatelessSpawnInfo&)>> SpawnSetters;

		if (SpawnModule->bProcessSpawnRate)
		{
			FNiagaraDistributionRangeFloat RateRange;
			if (CascadeConvStateless::FlattenToRangeFloat(SpawnModule->Rate.Distribution, RateRange))
			{
				float RateMin = RateRange.Min;
				float RateMax = RateRange.Max;

				// Fold in a constant RateScale (a varying rate scale needs a dynamic input the stateless path can't express).
				FNiagaraDistributionRangeFloat ScaleRange;
				if (CascadeConvStateless::FlattenToRangeFloat(SpawnModule->RateScale.Distribution, ScaleRange) && FMath::IsNearlyEqual(ScaleRange.Min, ScaleRange.Max))
				{
					RateMin *= ScaleRange.Min;
					RateMax *= ScaleRange.Min;
				}

				if (RateMax > 0.0f)
				{
					SpawnSetters.Add([RateMin, RateMax](FNiagaraStatelessSpawnInfo& Info) { SetSpawnInfoRate(Info, RateMin, RateMax); });
				}
			}
			else
			{
				Log(TEXT("Spawn rate distribution is a curve or parameter; not expressible as a stateless spawn rate (using default)."), ENiagaraMessageSeverity::Warning);
			}
		}

		if (SpawnModule->bProcessBurstList)
		{
			for (const FParticleBurst& Burst : SpawnModule->BurstList)
			{
				const int32 CountLow = Burst.CountLow;
				const int32 Count = Burst.Count;
				const float Time = Burst.Time;
				SpawnSetters.Add([CountLow, Count, Time](FNiagaraStatelessSpawnInfo& Info) { SetSpawnInfoBurst(Info, CountLow, Count, Time); });
			}
		}

		if (SpawnSetters.Num() == 0)
		{
			// Nothing to spawn; disable the default spawn info so the emitter doesn't emit a stray particle.
			if (FNiagaraStatelessSpawnInfo* Info = StatelessEmitter->GetSpawnInfoByIndex(0))
			{
				Info->bEnabled = false;
			}
			return;
		}

		for (int32 Index = 0; Index < SpawnSetters.Num(); ++Index)
		{
			FNiagaraStatelessSpawnInfo* Info = (Index < StatelessEmitter->GetNumSpawnInfos()) ? StatelessEmitter->GetSpawnInfoByIndex(Index) : &StatelessEmitter->AddSpawnInfo();
			if (Info != nullptr)
			{
				SpawnSetters[Index](*Info);
			}
		}

		// Disable any leftover default spawn infos beyond the ones we populated.
		for (int32 Index = SpawnSetters.Num(); Index < StatelessEmitter->GetNumSpawnInfos(); ++Index)
		{
			if (FNiagaraStatelessSpawnInfo* Info = StatelessEmitter->GetSpawnInfoByIndex(Index))
			{
				Info->bEnabled = false;
			}
		}
	}

	// Replace the default sprite renderer with one built from the Cascade required module. Phase B handles sprite emitters
	// (null type data); mesh/ribbon renderers are left as the default sprite renderer with a warning until Phase C.
	void ConfigureRenderer(UNiagaraStatelessEmitter* StatelessEmitter, UParticleModuleTypeDataBase* TypeData, UParticleModuleRequired* Required, FLogFn Log)
	{
		if (Required == nullptr)
		{
			return;
		}

		FName CustomSortBinding;
		UNiagaraRendererProperties* NewRenderer = nullptr;

		// Sprite (null type data) and GPU sprite emitters use the sprite renderer; mesh type data uses the mesh renderer.
		// Ribbon/beam/anim-trail have no stateless renderer path yet, so they keep the template's default sprite renderer.
		if (TypeData == nullptr || TypeData->IsA<UParticleModuleTypeDataGpu>())
		{
			NewRenderer = CascadeConvRenderers::BuildSpriteRendererProperties(TypeData, Required, StatelessEmitter, CustomSortBinding, Log);
		}
		else if (UParticleModuleTypeDataMesh* MeshTypeData = Cast<UParticleModuleTypeDataMesh>(TypeData))
		{
			NewRenderer = CascadeConvRenderers::BuildMeshRendererProperties(TypeData, Required, StatelessEmitter, CustomSortBinding, Log);

			// Cascade bakes the mesh type-data's RollPitchYawRange (authored in degrees) into the mesh orientation; apply it
			// as an initial mesh orientation so it isn't lost (and composes with any Mesh Rotation module).
			if (!CascadeConv::DistributionAlwaysEqualsFloat(MeshTypeData->RollPitchYawRange.Distribution, 0.0f))
			{
				FNiagaraDistributionRangeVector3 RollPitchYawDegrees;
				if (CascadeConvStateless::FlattenToRangeVector3(MeshTypeData->RollPitchYawRange.Distribution, RollPitchYawDegrees))
				{
					AddMeshOrientationDegrees(StatelessEmitter, RollPitchYawDegrees);
				}
				else
				{
					Log(TEXT("Mesh type-data RollPitchYawRange is a curve or parameter; not flattenable to a stateless initial mesh orientation (using default)."), ENiagaraMessageSeverity::Warning);
				}
				FIntVector ScaleAxes;
				if (CascadeConvRenderers::GetMeshPreRotationScaleAxes(MeshTypeData, ScaleAxes) && ScaleAxes != FIntVector(0, 1, 2))
				{
					Log(TEXT("Cascade scales the mesh after its RollPitchYaw pre-rotation; lightweight emitters scale it before, so a non-uniform mesh scale lands on different axes."), ENiagaraMessageSeverity::Warning);
				}
			}
		}
		else
		{
			Log(FString::Printf(TEXT("Stateless renderer conversion for type data \"%ls\" is not supported; keeping the default sprite renderer."), *TypeData->GetClass()->GetName()), ENiagaraMessageSeverity::Warning);
			return;
		}

		if (NewRenderer == nullptr)
		{
			return;
		}

		if (CustomSortBinding != NAME_None)
		{
			Log(TEXT("Renderer custom sort binding is not applied on stateless emitters (Phase C)."), ENiagaraMessageSeverity::Warning);
		}

		// Remove the default renderer the stateless template added, then add the converted one.
		TArray<UNiagaraRendererProperties*> ExistingRenderers = StatelessEmitter->GetRenderers();
		for (UNiagaraRendererProperties* Existing : ExistingRenderers)
		{
			StatelessEmitter->RemoveRenderer(Existing, FGuid());
		}

		StatelessEmitter->AddRenderer(NewRenderer, FGuid());
	}

	// Populate the always-on InitializeParticle module's lifetime/colour/size from the Cascade spawn-time modules.
	void ConfigureInitializeParticle(UNiagaraStatelessEmitter* StatelessEmitter, UParticleLODLevel* Lod, FLogFn Log)
	{
		UNiagaraStatelessModule_InitializeParticle* InitModule = const_cast<UNiagaraStatelessModule_InitializeParticle*>(StatelessEmitter->GetModule<UNiagaraStatelessModule_InitializeParticle>());
		if (InitModule == nullptr)
		{
			Log(TEXT("Stateless template has no InitializeParticle module; lifetime/colour/size were not converted."), ENiagaraMessageSeverity::Error);
			return;
		}

		bool bHasSize = false;
		bool bHasColor = false;
		for (UParticleModule* Module : Lod->Modules)
		{
			if (Module == nullptr || !Module->bEnabled)
			{
				continue;
			}

			bHasSize |= Module->IsA<UParticleModuleSize>();
			bHasColor |= Module->IsA<UParticleModuleColor>() || Module->IsA<UParticleModuleColorOverLife>();

			if (UParticleModuleLifetime* Lifetime = Cast<UParticleModuleLifetime>(Module))
			{
				if (!CascadeConvStateless::FlattenToRangeFloat(Lifetime->Lifetime.Distribution, InitModule->LifetimeDistribution))
				{
					Log(TEXT("Lifetime distribution is a curve or parameter; not flattenable to a stateless lifetime range (using default)."), ENiagaraMessageSeverity::Warning);
				}
			}
			else if (UParticleModuleColor* Color = Cast<UParticleModuleColor>(Module))
			{
				if (!CascadeConvStateless::FlattenToColor(Color->StartColor.Distribution, Color->StartAlpha.Distribution, InitModule->ColorDistribution))
				{
					Log(TEXT("Initial colour distribution is a curve or parameter; not flattenable to a stateless colour (using default)."), ENiagaraMessageSeverity::Warning);
				}
			}
			else if (UParticleModuleSize* Size = Cast<UParticleModuleSize>(Module))
			{
				// Set both sprite size (X/Y) and mesh scale from Cascade StartSize; the active renderer uses the relevant one.
				// Mesh scale is uniform in Cascade (driven by X), so replicate X across all axes rather than use per-axis values.
				if (!CascadeConvStateless::FlattenToRangeVector2(Size->StartSize.Distribution, InitModule->SpriteSizeDistribution))
				{
					Log(TEXT("Initial size distribution is a curve or parameter; not flattenable to a stateless sprite size (using default)."), ENiagaraMessageSeverity::Warning);
				}

				// GPU sprites clamp initial size to the emitter max size; reproduce it so an authored Min > Max matches the source.
				FVector ClampedMin, ClampedMax;
				if (CascadeConv::GetClampedGpuSpriteStartSize(Lod->TypeDataModule, Size->StartSize, ClampedMin, ClampedMax))
				{
					const FVector2f NewMin(static_cast<float>(ClampedMin.X), static_cast<float>(ClampedMin.Y));
					const FVector2f NewMax(static_cast<float>(ClampedMax.X), static_cast<float>(ClampedMax.Y));
					if (NewMin.Equals(NewMax))
					{
						InitModule->SpriteSizeDistribution.InitConstant(NewMin);
					}
					else
					{
						InitModule->SpriteSizeDistribution.Mode = ENiagaraDistributionMode::NonUniformRange;
						InitModule->SpriteSizeDistribution.Min = NewMin;
						InitModule->SpriteSizeDistribution.Max = NewMax;
					}
					Log(TEXT("GPU sprite initial size has a component exceeding the emitter max size; clamped to match the GPU (CPU sprites do not clamp)."), ENiagaraMessageSeverity::Warning);
				}

				CascadeConvStateless::FlattenToRangeVector3Uniform(Size->StartSize.Distribution, InitModule->MeshScaleDistribution);
			}
		}

		// Cascade zero-initialises particles, so without a module setting them size and colour stay zero.
		if (!bHasSize)
		{
			InitModule->SpriteSizeDistribution.InitConstant(FVector2f::ZeroVector);
			InitModule->MeshScaleDistribution.InitConstant(FVector3f::ZeroVector);
		}
		if (!bHasColor)
		{
			InitModule->ColorDistribution.InitConstant(FLinearColor(0.0f, 0.0f, 0.0f, 0.0f));
		}
	}

	// Compose a set of Cascade size-scale distributions into the single stateless scale module for the emitter's renderer:
	// a mesh emitter uses Scale Mesh Size (Vec3), otherwise Scale Sprite Size (Vec2). Multiple size modules are multiplied
	// together (rather than the first winning) so e.g. a constant scale and an over-life curve combine. Curves are preserved.
	void ApplySizeScaleModules(UNiagaraStatelessEmitter* StatelessEmitter, const TArray<UDistribution*>& ScaleDistributions, FLogFn Log)
	{
		if (ScaleDistributions.Num() == 0)
		{
			return;
		}

		bool bIsMesh = false;
		for (UNiagaraRendererProperties* Renderer : StatelessEmitter->GetRenderers())
		{
			if (Renderer != nullptr && Renderer->IsA<UNiagaraMeshRendererProperties>())
			{
				bIsMesh = true;
				break;
			}
		}

		bool bComposed = false;
		bool bLostRangeSpread = false;
		if (bIsMesh)
		{
			if (UNiagaraStatelessModule_ScaleMeshSize* ScaleMeshSize = EnableStatelessModule<UNiagaraStatelessModule_ScaleMeshSize>(StatelessEmitter))
			{
				bComposed = CascadeConvStateless::ComposeScaleToVector3Uniform(ScaleDistributions, ScaleMeshSize->ScaleDistribution, bLostRangeSpread);
				if (!bComposed)
				{
					Log(TEXT("A size-scale distribution is a parameter; not flattenable to a stateless mesh-size scale (using default)."), ENiagaraMessageSeverity::Warning);
				}
			}
		}
		else
		{
			if (UNiagaraStatelessModule_ScaleSpriteSize* ScaleSpriteSize = EnableStatelessModule<UNiagaraStatelessModule_ScaleSpriteSize>(StatelessEmitter))
			{
				bComposed = CascadeConvStateless::ComposeScaleToVector2(ScaleDistributions, ScaleSpriteSize->ScaleDistribution, bLostRangeSpread);
				if (!bComposed)
				{
					Log(TEXT("A size-scale distribution is a parameter; not flattenable to a stateless sprite-size scale (using default)."), ENiagaraMessageSeverity::Warning);
				}
			}
		}

		if (bComposed && ScaleDistributions.Num() > 1)
		{
			Log(FString::Printf(TEXT("Combined %d size-scale modules into the single stateless Scale module by multiplying them."), ScaleDistributions.Num()), ENiagaraMessageSeverity::Info);
		}
		if (bLostRangeSpread)
		{
			Log(TEXT("A size-scale range met an over-life curve; the range was folded to its midpoint (per-particle spread not captured)."), ENiagaraMessageSeverity::Warning);
		}
	}

	// Set a sprite renderer to automatic facing/alignment so an explicit facing/alignment axis lock takes effect.
	void SetSpriteRenderersAutomatic(UNiagaraStatelessEmitter* StatelessEmitter)
	{
		for (UNiagaraRendererProperties* Renderer : StatelessEmitter->GetRenderers())
		{
			if (UNiagaraSpriteRendererProperties* Sprite = Cast<UNiagaraSpriteRendererProperties>(Renderer))
			{
				Sprite->Alignment = ENiagaraSpriteAlignment::Automatic;
				Sprite->FacingMode = ENiagaraSpriteFacingMode::Automatic;
			}
		}
	}

	// Enable and configure the stateless modules that map from the Cascade LOD's motion/location/appearance modules.
	// Curves are flattened to constant/range (over-life gradient support for colour/size is a follow-up); mesh rotation
	// is deferred with the mesh renderer.
	void ConfigureModules(UNiagaraStatelessEmitter* StatelessEmitter, UParticleLODLevel* Lod, UParticleModuleRequired* Required, FLogFn Log)
	{
		// Size-scale modules all map to the one stateless Scale module; collect them and compose (multiply) once after the loop.
		TArray<UDistribution*> SizeScaleDistributions;

		for (UParticleModule* Module : Lod->Modules)
		{
			if (Module == nullptr || !Module->bEnabled)
			{
				continue;
			}

			// Lifetime / initial Colour / initial Size are handled by ConfigureInitializeParticle; skip them here so they
			// don't trip the unmapped-module warning below.
			if (Module->IsA<UParticleModuleLifetime>() || Module->IsA<UParticleModuleColor>() || Module->IsA<UParticleModuleSize>())
			{
				continue;
			}

			if (UParticleModuleVelocity* Velocity = Cast<UParticleModuleVelocity>(Module))
			{
				// Stateless has a single Add Velocity module. Multiple LINEAR velocities combine by summing; radial maps to
				// the "from point" mode. A linear+radial or linear+cone combination can't share one module, so the extra
				// contribution is skipped with a warning.
				UNiagaraStatelessModule_AddVelocity* AddVelocity = const_cast<UNiagaraStatelessModule_AddVelocity*>(StatelessEmitter->GetModule<UNiagaraStatelessModule_AddVelocity>());
				if (AddVelocity != nullptr)
				{
					FNiagaraDistributionRangeVector3 LinearVelocity;
					const bool bLinearFlattened = CascadeConvStateless::FlattenToRangeVector3(Velocity->StartVelocity.Distribution, LinearVelocity);
					if (!bLinearFlattened)
					{
						Log(TEXT("Initial velocity distribution is a curve or parameter; not flattenable to a stateless linear velocity (using default)."), ENiagaraMessageSeverity::Warning);
					}
					const bool bHaveLinear = bLinearFlattened && (!LinearVelocity.Min.Equals(FVector3f::ZeroVector) || !LinearVelocity.Max.Equals(FVector3f::ZeroVector));

					FNiagaraDistributionRangeFloat RadialVelocity;
					const bool bHaveRadial = CascadeConvStateless::FlattenToRangeFloat(Velocity->StartVelocityRadial.Distribution, RadialVelocity) && (RadialVelocity.Min != 0.0f || RadialVelocity.Max != 0.0f);

					// Linear (summed if another linear module already set it).
					if (bHaveLinear)
					{
						if (!AddVelocity->IsModuleEnabled())
						{
							AddVelocity->SetIsModuleEnabled(true);
							AddVelocity->VelocityType = ENSM_VelocityType::Linear;
							AddVelocity->LinearVelocityDistribution = LinearVelocity;
						}
						else if (AddVelocity->VelocityType == ENSM_VelocityType::Linear)
						{
							FNiagaraDistributionRangeVector3& Existing = AddVelocity->LinearVelocityDistribution;
							Existing.Min += LinearVelocity.Min;
							Existing.Max += LinearVelocity.Max;
							Existing.Mode = Existing.Min.Equals(Existing.Max) ? ENiagaraDistributionMode::NonUniformConstant : ENiagaraDistributionMode::NonUniformRange;
						}
						else
						{
							Log(TEXT("A linear velocity cannot combine with the emitter's other velocity in a single stateless Add Velocity; this velocity was skipped."), ENiagaraMessageSeverity::Warning);
						}
					}

					// Radial -> "from point" (radiate from the emitter origin).
					if (bHaveRadial)
					{
						if (!AddVelocity->IsModuleEnabled())
						{
							AddVelocity->SetIsModuleEnabled(true);
							AddVelocity->VelocityType = ENSM_VelocityType::FromPoint;
							AddVelocity->PointOrigin.InitConstant(FVector3f::ZeroVector);
							AddVelocity->PointVelocityDistribution = RadialVelocity;
						}
						else
						{
							Log(TEXT("Initial radial velocity cannot combine with the emitter's other velocity in a single stateless Add Velocity; radial was skipped."), ENiagaraMessageSeverity::Warning);
						}
					}
				}
			}
			else if (UParticleModuleVelocityCone* VelocityCone = Cast<UParticleModuleVelocityCone>(Module))
			{
				UNiagaraStatelessModule_AddVelocity* AddVelocity = const_cast<UNiagaraStatelessModule_AddVelocity*>(StatelessEmitter->GetModule<UNiagaraStatelessModule_AddVelocity>());
				if (AddVelocity != nullptr)
				{
					if (AddVelocity->IsModuleEnabled())
					{
						Log(TEXT("A cone velocity module cannot combine with another velocity module in a single stateless Add Velocity; this cone velocity was skipped."), ENiagaraMessageSeverity::Warning);
					}
					else
					{
						AddVelocity->SetIsModuleEnabled(true);
						AddVelocity->VelocityType = ENSM_VelocityType::InCone;
						AddVelocity->ConeRotationType = ENSM_ConeRotationType::Direction;
						AddVelocity->ConeDirection.InitConstant(FVector3f(VelocityCone->Direction));
						if (!CascadeConvStateless::FlattenToRangeFloat(VelocityCone->Velocity.Distribution, AddVelocity->ConeVelocityDistribution))
						{
							Log(TEXT("Cone velocity distribution is a curve or parameter; not flattenable to a stateless cone velocity (using default)."), ENiagaraMessageSeverity::Warning);
						}
						// Cascade cone angle is a normalized angle (0-1 = 0-360 deg); the stateless cone angle is in degrees.
						FNiagaraDistributionRangeFloat Angle;
						if (CascadeConvStateless::FlattenToRangeFloat(VelocityCone->Angle.Distribution, Angle))
						{
							AddVelocity->ConeAngle = FMath::Clamp(Angle.Max * 360.0f, 0.0f, 360.0f);
						}
					}
				}
			}
			else if (UParticleModuleLocationPrimitiveSphere* Sphere = Cast<UParticleModuleLocationPrimitiveSphere>(Module))
			{
				UNiagaraStatelessModule_ShapeLocation* Shape = EnableStatelessModule<UNiagaraStatelessModule_ShapeLocation>(StatelessEmitter);
				if (Shape != nullptr)
				{
					Shape->ShapePrimitive = ENSM_ShapePrimitive::Sphere;
					Shape->SphereAxes.Mask = CascadeConvShapeLocation::MakeSphereAxisMask(Sphere->Positive_X, Sphere->Negative_X, Sphere->Positive_Y, Sphere->Negative_Y, Sphere->Positive_Z, Sphere->Negative_Z);
					if (!CascadeConvStateless::FlattenToRangeFloat(Sphere->StartRadius.Distribution, Shape->SphereRadius))
					{
						Log(TEXT("Sphere radius distribution is a curve or parameter; not flattenable to a stateless sphere radius (using default)."), ENiagaraMessageSeverity::Warning);
					}
				}
			}
			else if (UParticleModuleLocationPrimitiveCylinder* Cylinder = Cast<UParticleModuleLocationPrimitiveCylinder>(Module))
			{
				UNiagaraStatelessModule_ShapeLocation* Shape = EnableStatelessModule<UNiagaraStatelessModule_ShapeLocation>(StatelessEmitter);
				if (Shape != nullptr)
				{
					Shape->ShapePrimitive = ENSM_ShapePrimitive::Cylinder;
					if (!CascadeConvStateless::FlattenToRangeFloat(Cylinder->StartRadius.Distribution, Shape->CylinderRadius))
					{
						Log(TEXT("Cylinder radius distribution is a curve or parameter; not flattenable to a stateless cylinder radius (using default)."), ENiagaraMessageSeverity::Warning);
					}
					if (!CascadeConvStateless::FlattenToRangeFloat(Cylinder->StartHeight.Distribution, Shape->CylinderHeight))
					{
						Log(TEXT("Cylinder height distribution is a curve or parameter; not flattenable to a stateless cylinder height (using default)."), ENiagaraMessageSeverity::Warning);
					}
				}
			}
			// Initial location offset (and world offset). Sphere/Cylinder are sibling classes handled above, so this only
			// matches the plain Location / WorldOffset modules.
			else if (UParticleModuleLocation* Location = Cast<UParticleModuleLocation>(Module))
			{
				if (UNiagaraStatelessModule_InitializeParticle* InitModule = const_cast<UNiagaraStatelessModule_InitializeParticle*>(StatelessEmitter->GetModule<UNiagaraStatelessModule_InitializeParticle>()))
				{
					bool bWasConstant = false;
					if (!CascadeConvStateless::FlattenToConstVector3(Location->StartLocation.Distribution, InitModule->InitialPositionDistribution, bWasConstant))
					{
						Log(TEXT("Initial location distribution is a parameter; not flattenable to a stateless initial position (using default)."), ENiagaraMessageSeverity::Warning);
					}
					else if (!bWasConstant)
					{
						Log(TEXT("Initial location is a range or curve; flattened to a constant offset (spread not captured)."), ENiagaraMessageSeverity::Warning);
					}
				}
			}
			// Acceleration constant vector (checked before the base Acceleration module — sibling classes, order is defensive).
			else if (UParticleModuleAccelerationConstant* AccelConst = Cast<UParticleModuleAccelerationConstant>(Module))
			{
				if (UNiagaraStatelessModule_AccelerationForce* Force = EnableStatelessModule<UNiagaraStatelessModule_AccelerationForce>(StatelessEmitter))
				{
					Force->AccelerationDistribution.InitConstant(FVector3f(AccelConst->Acceleration));
				}
			}
			else if (UParticleModuleAccelerationOverLifetime* AccelOverLife = Cast<UParticleModuleAccelerationOverLifetime>(Module))
			{
				if (UNiagaraStatelessModule_AccelerationForce* Force = EnableStatelessModule<UNiagaraStatelessModule_AccelerationForce>(StatelessEmitter))
				{
					if (!CascadeConvStateless::FlattenToRangeVector3(AccelOverLife->AccelOverLife.Distribution, Force->AccelerationDistribution))
					{
						Log(TEXT("Acceleration-over-life distribution is a curve or parameter; flattened to the stateless constant acceleration (over-life variation not captured)."), ENiagaraMessageSeverity::Warning);
					}
				}
			}
			else if (UParticleModuleAccelerationDrag* Drag = Cast<UParticleModuleAccelerationDrag>(Module))
			{
				if (UNiagaraStatelessModule_Drag* DragModule = EnableStatelessModule<UNiagaraStatelessModule_Drag>(StatelessEmitter))
				{
					if (!CascadeConvStateless::FlattenToRangeFloat(Drag->DragCoefficientRaw.Distribution, DragModule->DragDistribution))
					{
						Log(TEXT("Drag coefficient distribution is a curve or parameter; not flattenable to a stateless drag (using default)."), ENiagaraMessageSeverity::Warning);
					}
				}
			}
			else if (UParticleModuleAcceleration* Acceleration = Cast<UParticleModuleAcceleration>(Module))
			{
				if (UNiagaraStatelessModule_AccelerationForce* Force = EnableStatelessModule<UNiagaraStatelessModule_AccelerationForce>(StatelessEmitter))
				{
					if (!CascadeConvStateless::FlattenToRangeVector3(Acceleration->Acceleration.Distribution, Force->AccelerationDistribution))
					{
						Log(TEXT("Acceleration distribution is a curve or parameter; flattened to the stateless constant acceleration (variation not captured)."), ENiagaraMessageSeverity::Warning);
					}
				}
			}
			else if (UParticleModuleRotationRate* RotationRate = Cast<UParticleModuleRotationRate>(Module))
			{
				if (UNiagaraStatelessModule_SpriteRotationRate* SpriteRotationRate = EnableStatelessModule<UNiagaraStatelessModule_SpriteRotationRate>(StatelessEmitter))
				{
					// Cascade rotation rate is a normalized angle (rotations/sec); the stateless module works in deg/s.
					FNiagaraDistributionRangeFloat Rate;
					if (CascadeConvStateless::FlattenToRangeFloat(RotationRate->StartRotationRate.Distribution, Rate))
					{
						Rate.Min *= 360.0f;
						Rate.Max *= 360.0f;
						SpriteRotationRate->RotationRateDistribution = Rate;
					}
					else
					{
						Log(TEXT("Rotation-rate distribution is a curve or parameter; not flattenable to a stateless rotation rate (using default)."), ENiagaraMessageSeverity::Warning);
					}
				}
			}
			else if (UParticleModuleRotation* Rotation = Cast<UParticleModuleRotation>(Module))
			{
				// Initial sprite rotation lives on the always-on InitializeParticle module.
				if (UNiagaraStatelessModule_InitializeParticle* InitModule = const_cast<UNiagaraStatelessModule_InitializeParticle*>(StatelessEmitter->GetModule<UNiagaraStatelessModule_InitializeParticle>()))
				{
					FNiagaraDistributionRangeFloat Angle;
					if (CascadeConvStateless::FlattenToRangeFloat(Rotation->StartRotation.Distribution, Angle))
					{
						// Cascade start rotation is a normalized angle (0-1 rotations); the stateless value is in degrees.
						Angle.Min *= 360.0f;
						Angle.Max *= 360.0f;
						InitModule->SpriteRotationDistribution = Angle;
					}
					else
					{
						Log(TEXT("Initial rotation distribution is a curve or parameter; not flattenable to a stateless sprite rotation (using default)."), ENiagaraMessageSeverity::Warning);
					}
				}
			}
			else if (UParticleModuleSubUV* SubUV = Cast<UParticleModuleSubUV>(Module))
			{
				if (UNiagaraStatelessModule_SubUVAnimation* SubUVAnim = EnableStatelessModule<UNiagaraStatelessModule_SubUVAnimation>(StatelessEmitter))
				{
					SubUVAnim->AnimationMode = ENSMSubUVAnimation_Mode::Linear;
					if (Required != nullptr)
					{
						SubUVAnim->NumFrames = FMath::Max(1, Required->SubImages_Horizontal * Required->SubImages_Vertical);
					}
				}
			}
			else if (UParticleModuleCameraOffset* CameraOffset = Cast<UParticleModuleCameraOffset>(Module))
			{
				if (UNiagaraStatelessModule_CameraOffset* CameraOffsetModule = EnableStatelessModule<UNiagaraStatelessModule_CameraOffset>(StatelessEmitter))
				{
					if (CascadeConvStateless::FlattenToFloatCurve(CameraOffset->CameraOffset.Distribution, CameraOffsetModule->CameraOffsetDistribution))
					{
						if (CameraOffset->UpdateMethod != EPCOUM_DirectSet)
						{
							Log(TEXT("Camera-offset update method is not Direct Set; the stateless camera offset is applied directly."), ENiagaraMessageSeverity::Warning);
						}
					}
					else
					{
						Log(TEXT("Camera-offset distribution is a curve or parameter; not flattenable to a stateless camera offset (using default)."), ENiagaraMessageSeverity::Warning);
					}
				}
			}
			else if (UParticleModuleOrientationAxisLock* AxisLock = Cast<UParticleModuleOrientationAxisLock>(Module))
			{
				// EPAL_X/Y/Z lock the sprite facing (normal); EPAL_ROTATE_X/Y/Z lock the sprite alignment (up).
				FVector3f AxisVector = FVector3f::ZeroVector;
				bool bWriteFacing = false;
				bool bWriteAlignment = false;
				switch (AxisLock->LockAxisFlags)
				{
				case EPAL_X: AxisVector = FVector3f(1.0f, 0.0f, 0.0f); bWriteFacing = true; break;
				case EPAL_Y: AxisVector = FVector3f(0.0f, 1.0f, 0.0f); bWriteFacing = true; break;
				case EPAL_Z: AxisVector = FVector3f(0.0f, 0.0f, 1.0f); bWriteFacing = true; break;
				case EPAL_NEGATIVE_X: AxisVector = FVector3f(-1.0f, 0.0f, 0.0f); bWriteFacing = true; break;
				case EPAL_NEGATIVE_Y: AxisVector = FVector3f(0.0f, -1.0f, 0.0f); bWriteFacing = true; break;
				case EPAL_NEGATIVE_Z: AxisVector = FVector3f(0.0f, 0.0f, -1.0f); bWriteFacing = true; break;
				case EPAL_ROTATE_X: AxisVector = FVector3f(1.0f, 0.0f, 0.0f); bWriteAlignment = true; break;
				case EPAL_ROTATE_Y: AxisVector = FVector3f(0.0f, 1.0f, 0.0f); bWriteAlignment = true; break;
				case EPAL_ROTATE_Z: AxisVector = FVector3f(0.0f, 0.0f, 1.0f); bWriteAlignment = true; break;
				default: break; // EPAL_NONE / unknown: nothing to lock.
				}

				if (bWriteFacing || bWriteAlignment)
				{
					if (UNiagaraStatelessModule_SpriteFacingAndAlignment* Facing = EnableStatelessModule<UNiagaraStatelessModule_SpriteFacingAndAlignment>(StatelessEmitter))
					{
						Facing->bSpriteFacingEnabled = bWriteFacing;
						Facing->bSpriteAlignmentEnabled = bWriteAlignment;
						if (bWriteFacing)
						{
							Facing->SpriteFacing.InitConstant(AxisVector);
						}
						if (bWriteAlignment)
						{
							Facing->SpriteAlignment.InitConstant(AxisVector);
						}
						SetSpriteRenderersAutomatic(StatelessEmitter);
					}
				}
			}
			else if (UParticleModuleColorScaleOverLife* ColorScaleOverLife = Cast<UParticleModuleColorScaleOverLife>(Module))
			{
				if (UNiagaraStatelessModule_ScaleColor* ScaleColor = EnableSingleUseModule<UNiagaraStatelessModule_ScaleColor>(StatelessEmitter, TEXT("Multiple colour modules map to the single stateless Scale Colour module; only the first was applied."), Log))
				{
					if (!CascadeConvStateless::FlattenToColorCurve(ColorScaleOverLife->ColorScaleOverLife.Distribution, ColorScaleOverLife->AlphaScaleOverLife.Distribution, ScaleColor->ScaleDistribution))
					{
						Log(TEXT("Colour-scale-over-life distribution is a parameter; not flattenable to a stateless scale colour (using default)."), ENiagaraMessageSeverity::Warning);
					}
				}
			}
			else if (UParticleModuleColorOverLife* ColorOverLife = Cast<UParticleModuleColorOverLife>(Module))
			{
				if (UNiagaraStatelessModule_ScaleColor* ScaleColor = EnableSingleUseModule<UNiagaraStatelessModule_ScaleColor>(StatelessEmitter, TEXT("Multiple colour modules map to the single stateless Scale Colour module; only the first was applied."), Log))
				{
					if (!CascadeConvStateless::FlattenToColorCurve(ColorOverLife->ColorOverLife.Distribution, ColorOverLife->AlphaOverLife.Distribution, ScaleColor->ScaleDistribution))
					{
						Log(TEXT("Colour-over-life distribution is a parameter; not flattenable to a stateless scale colour (using default)."), ENiagaraMessageSeverity::Warning);
					}
				}
			}
			else if (UParticleModuleSizeScale* SizeScale = Cast<UParticleModuleSizeScale>(Module))
			{
				SizeScaleDistributions.Add(SizeScale->SizeScale.Distribution);
			}
			else if (UParticleModuleSizeMultiplyLife* SizeMultiplyLife = Cast<UParticleModuleSizeMultiplyLife>(Module))
			{
				SizeScaleDistributions.Add(SizeMultiplyLife->LifeMultiplier.Distribution);
			}
			else if (UParticleModuleParameterDynamic* ParameterDynamic = Cast<UParticleModuleParameterDynamic>(Module))
			{
				if (UNiagaraStatelessModule_DynamicMaterialParameters* DynamicMaterial = EnableStatelessModule<UNiagaraStatelessModule_DynamicMaterialParameters>(StatelessEmitter))
				{
					DynamicMaterial->bParameter0Enabled = true;
					FNiagaraStatelessDynamicParameterSet& ParameterSet = DynamicMaterial->Parameter0;
					FNiagaraDistributionFloat* Channels[4] = { &ParameterSet.XChannelDistribution, &ParameterSet.YChannelDistribution, &ParameterSet.ZChannelDistribution, &ParameterSet.WChannelDistribution };
					bool bChannelSet[4] = { false, false, false, false };

					const int32 NumChannels = FMath::Min(ParameterDynamic->DynamicParams.Num(), 4);
					for (int32 ChannelIndex = 0; ChannelIndex < NumChannels; ++ChannelIndex)
					{
						const FEmitterDynamicParameter& Param = ParameterDynamic->DynamicParams[ChannelIndex];
						if (Param.ValueMethod == EDPV_UserSet)
						{
							if (CascadeConvStateless::FlattenToFloatCurve(Param.ParamValue.Distribution, *Channels[ChannelIndex]))
							{
								bChannelSet[ChannelIndex] = true;
							}
						}
						else if (Param.ValueMethod != EDPV_AutoSet)
						{
							// Velocity-derived channels can't be expressed statelessly.
							Log(TEXT("A dynamic material parameter channel is velocity-derived; not supported in stateless (channel left at default)."), ENiagaraMessageSeverity::Warning);
						}
					}

					// Only write the channels Cascade actually drives so unused channels keep the material default.
					ParameterSet.bXChannelEnabled = bChannelSet[0];
					ParameterSet.bYChannelEnabled = bChannelSet[1];
					ParameterSet.bZChannelEnabled = bChannelSet[2];
					ParameterSet.bWChannelEnabled = bChannelSet[3];
				}
			}
			else if (UParticleModuleMeshRotation* MeshRotation = Cast<UParticleModuleMeshRotation>(Module))
			{
				FNiagaraDistributionRangeVector3 RotationDegrees;
				if (CascadeConvStateless::FlattenToRangeVector3(MeshRotation->StartRotation.Distribution, RotationDegrees))
				{
					// Cascade mesh rotation is authored in normalized turns; the stateless module is in degrees. Compose
					// with any orientation already applied from the mesh type-data RollPitchYaw.
					RotationDegrees.Min *= 360.0f;
					RotationDegrees.Max *= 360.0f;
					AddMeshOrientationDegrees(StatelessEmitter, RotationDegrees);
				}
				else
				{
					Log(TEXT("Mesh rotation distribution is a curve or parameter; not flattenable to a stateless initial mesh orientation (using default)."), ENiagaraMessageSeverity::Warning);
				}
				if (MeshRotation->bInheritParent)
				{
					Log(TEXT("Mesh rotation \"Inherit Parent\" has no stateless equivalent and was not applied."), ENiagaraMessageSeverity::Warning);
				}
			}
			else if (UParticleModuleMeshRotationRateMultiplyLife* MeshRotationRateMultiplyLife = Cast<UParticleModuleMeshRotationRateMultiplyLife>(Module))
			{
				// Apply the over-life multiplier as the Mesh Rotation Rate module's rate-scale curve. Uses the shared single
				// instance (don't enable it here — the base-rate case does that); if there's no base rate module the scale is a no-op.
				if (UNiagaraStatelessModule_MeshRotationRate* MeshRotationRateModule = const_cast<UNiagaraStatelessModule_MeshRotationRate*>(StatelessEmitter->GetModule<UNiagaraStatelessModule_MeshRotationRate>()))
				{
					if (CascadeConvStateless::FlattenToCurveVector3(MeshRotationRateMultiplyLife->LifeMultiplier.Distribution, MeshRotationRateModule->RateScaleDistribution))
					{
						MeshRotationRateModule->bUseRateScale = true;
					}
					else
					{
						Log(TEXT("Mesh rotation-rate over-life multiplier is a parameter; not applied (base rate only)."), ENiagaraMessageSeverity::Warning);
					}
				}
			}
			else if (UParticleModuleMeshRotationRate* MeshRotationRate = Cast<UParticleModuleMeshRotationRate>(Module))
			{
				if (UNiagaraStatelessModule_MeshRotationRate* MeshRotationRateModule = EnableSingleUseModule<UNiagaraStatelessModule_MeshRotationRate>(StatelessEmitter, TEXT("Multiple mesh rotation-rate modules map to the single stateless Mesh Rotation Rate module; only the first was applied."), Log))
				{
					FNiagaraDistributionRangeVector3 Rate;
					if (CascadeConvStateless::FlattenToRangeVector3(MeshRotationRate->StartRotationRate.Distribution, Rate))
					{
						// Cascade mesh rotation rate is authored in normalized turns/sec; the stateless module is in deg/s.
						Rate.Min *= 360.0f;
						Rate.Max *= 360.0f;
						MeshRotationRateModule->RotationRateDistribution = Rate;
					}
					else
					{
						Log(TEXT("Mesh rotation-rate distribution is a curve or parameter; not flattenable to a stateless mesh rotation rate (using default)."), ENiagaraMessageSeverity::Warning);
					}
				}
			}
			else if (UParticleModuleLight* Light = Cast<UParticleModuleLight>(Module))
			{
				// A light emitter needs both the light attributes and a light renderer.
				if (UNiagaraStatelessModule_LightAttributes* LightAttributes = EnableStatelessModule<UNiagaraStatelessModule_LightAttributes>(StatelessEmitter))
				{
					LightAttributes->bApplyRadius = true;
					CascadeConvStateless::FlattenToFloatCurve(Light->RadiusScale.Distribution, LightAttributes->Radius);
					if (!Light->bUseInverseSquaredFalloff)
					{
						LightAttributes->bApplyFalloffExponent = true;
						CascadeConvStateless::FlattenToFloatCurve(Light->LightExponent.Distribution, LightAttributes->FalloffExponent);
					}
				}

				UNiagaraLightRendererProperties* LightRenderer = NewObject<UNiagaraLightRendererProperties>(StatelessEmitter);
				LightRenderer->bUseInverseSquaredFalloff = Light->bUseInverseSquaredFalloff;
				LightRenderer->bAlphaScalesBrightness = true;
				LightRenderer->bAffectsTranslucency = Light->bAffectsTranslucency;
				StatelessEmitter->AddRenderer(LightRenderer, FGuid());

				if (Light->bHighQualityLights)
				{
					Log(TEXT("High-quality (component) light is converted as a standard light renderer in the stateless emitter."), ENiagaraMessageSeverity::Warning);
				}
				Log(TEXT("Light colour-scale / brightness-over-life are not applied to the stateless light (colour comes from the particle colour)."), ENiagaraMessageSeverity::Warning);
			}
			else if (UParticleModuleMeshMaterial* MeshMaterial = Cast<UParticleModuleMeshMaterial>(Module))
			{
				// Apply the material overrides to the mesh renderer built in ConfigureRenderer.
				UNiagaraMeshRendererProperties* MeshRenderer = nullptr;
				for (UNiagaraRendererProperties* Renderer : StatelessEmitter->GetRenderers())
				{
					MeshRenderer = Cast<UNiagaraMeshRendererProperties>(Renderer);
					if (MeshRenderer != nullptr)
					{
						break;
					}
				}

				if (MeshRenderer != nullptr && MeshMaterial->MeshMaterials.Num() > 0)
				{
					MeshRenderer->bOverrideMaterials = true;
					MeshRenderer->OverrideMaterials.Reset();
					for (UMaterialInterface* Material : MeshMaterial->MeshMaterials)
					{
						FNiagaraMeshMaterialOverride Override;
						Override.ExplicitMat = Material;
						MeshRenderer->OverrideMaterials.Add(Override);
					}
				}
				else if (MeshRenderer == nullptr)
				{
					Log(TEXT("Mesh material module on an emitter without a mesh renderer; material overrides were not applied."), ENiagaraMessageSeverity::Warning);
				}
			}
			else
			{
				// Surface every eligible-but-unmapped module so its dropped effect is visible rather than silent.
				Log(FString::Printf(TEXT("No stateless mapping for module \"%ls\"; its effect is omitted from the Lightweight emitter."), *Module->GetClass()->GetName()), ENiagaraMessageSeverity::Warning);
			}
		}

		ApplySizeScaleModules(StatelessEmitter, SizeScaleDistributions, Log);
	}
}

void CascadeConvStateless::BuildStatelessEmitter(UNiagaraStatelessEmitter* StatelessEmitter, UParticleEmitter* CascadeEmitter, UParticleLODLevel* Lod, int32 SortOrderHint, FLogFn Log)
{
	if (StatelessEmitter == nullptr || Lod == nullptr)
	{
		return;
	}

	UParticleModuleRequired* Required = Lod->RequiredModule;
	UParticleModuleTypeDataBase* TypeData = Lod->TypeDataModule;

	// Stateless emitters always simulate in local space; a world-space Cascade emitter will diverge on position-affecting motion.
	if (Required != nullptr && !Required->bUseLocalSpace)
	{
		Log(TEXT("Stateless emitters always simulate in local space, but the Cascade emitter is world space; position-affecting motion may differ."), ENiagaraMessageSeverity::Warning);
	}
	if (Required != nullptr && !Required->EmitterRotation.IsZero())
	{
		Log(FString::Printf(TEXT("Required module Emitter Rotation (%s) is not converted; spawn locations, velocities and accelerations are not rotated."), *Required->EmitterRotation.ToString()), ENiagaraMessageSeverity::Error);
	}
	if (Required != nullptr && Required->EmitterOrigin != FVector::ZeroVector)
	{
		Log(FString::Printf(TEXT("Required module Emitter Origin (%s) is not converted; particles spawn relative to the component origin."), *Required->EmitterOrigin.ToString()), ENiagaraMessageSeverity::Error);
	}

	if (CascadeEmitter != nullptr && CascadeConv::Utils::AddQualityLevelSpawnCountScale(StatelessEmitter->GetScalabilityOverrides(), CascadeEmitter->QualityLevelSpawnRateScale) > 0)
	{
		// Stateless bursts round scaled counts down with a minimum of one; Cascade rounds up and skips them at a zero scale.
		Log(FString::Printf(TEXT("QualityLevelSpawnRateScale (%g) converted to spawn count scale overrides, assuming Niagara quality levels match EffectsQuality and reference level %d; scaled burst counts round down, and never below one."), CascadeEmitter->QualityLevelSpawnRateScale, CascadeConv::Utils::GetQualityLevelSpawnRateScaleReferenceLevel()), CascadeEmitter->QualityLevelSpawnRateScale <= 0.0f ? ENiagaraMessageSeverity::Warning : ENiagaraMessageSeverity::Info);
	}

	ConfigureEmitterState(StatelessEmitter, Required, Log);
	ConfigureSpawn(StatelessEmitter, Lod->SpawnModule, Log);
	ConfigureRenderer(StatelessEmitter, TypeData, Required, Log);
	ConfigureInitializeParticle(StatelessEmitter, Lod, Log);
	ConfigureModules(StatelessEmitter, Lod, Required, Log);

	// Preserve Cascade's draw order (emitter array index) on every renderer, matching the stateful path.
	for (UNiagaraRendererProperties* Renderer : StatelessEmitter->GetRenderers())
	{
		if (Renderer != nullptr)
		{
			Renderer->SortOrderHint = SortOrderHint;
		}
	}
}
