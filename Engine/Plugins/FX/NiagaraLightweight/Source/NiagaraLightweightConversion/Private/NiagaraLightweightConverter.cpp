// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "NiagaraLightweightConverter.h"

#include "NiagaraLightweightConversionModule.h"
#include "ViewModels/NiagaraSystemViewModel.h"
#include "Framework/Notifications/NotificationManager.h"
#include "NiagaraConstants.h"
#include "NiagaraDataInterfaceCurveBase.h"
#include "NiagaraEditorModule.h"
#include "NiagaraEmitter.h"
#include "NiagaraEmitterHandle.h"
#include "NiagaraGraph.h"
#include "NiagaraNodeFunctionCall.h"
#include "NiagaraNodeInput.h"
#include "NiagaraNodeOutput.h"
#include "NiagaraOverviewNode.h"
#include "NiagaraScriptSource.h"
#include "NiagaraScriptVariable.h"
#include "NiagaraSystem.h"
#include "NiagaraSystemEditorData.h"
#include "ViewModels/NiagaraEmitterHandleViewModel.h"
#include "ViewModels/Stack/NiagaraStackGraphUtilities.h"
#include "Widgets/Notifications/SNotificationList.h"
#include "Stateless/NiagaraStatelessEmitter.h"
#include "Stateless/NiagaraStatelessEmitterTemplate.h"
#include "Stateless/NiagaraStatelessModule.h"
#include "Stateless/Modules/NiagaraStatelessModule_InitializeParticle.h"
#include "Stateless/Modules/NiagaraStatelessModule_GravityForce.h"
#include "Stateless/Modules/NiagaraStatelessModule_Drag.h"
#include "Stateless/Modules/NiagaraStatelessModule_CameraOffset.h"
#include "Stateless/Modules/NiagaraStatelessModule_AccelerationForce.h"
#include "Stateless/Modules/NiagaraStatelessModule_AddVelocity.h"
#include "Stateless/Modules/NiagaraStatelessModule_DynamicMaterialParameters.h"
#include "Stateless/Modules/NiagaraStatelessModule_ScaleColor.h"
#include "Stateless/Modules/NiagaraStatelessModule_ScaleMeshSize.h"
#include "Stateless/Modules/NiagaraStatelessModule_LightAttributes.h"
#include "Stateless/Modules/NiagaraStatelessModule_ShapeLocation.h"
#include "NiagaraScratchPadContainer.h"
#include "NiagaraDataInterfaceCurve.h"
#include "NiagaraDataInterfaceColorCurve.h"
#include "NiagaraDataInterfaceVectorCurve.h"
#include "ViewModels/Stack/NiagaraParameterHandle.h"
#include "Stateless/NiagaraStatelessDistribution.h"
#include "EdGraphSchema_Niagara.h"
#include "ScopedTransaction.h"
#include "Modules/ModuleManager.h"
#include "UObject/NoExportTypes.h"
#include "UObject/UnrealType.h"

#define LOCTEXT_NAMESPACE "NiagaraLightweightConverter"

namespace NiagaraLightweightConversion
{
	// Reads a constant module input from RapidIterationParameters (Constants.<Emitter>.<Module>.<Input>).
	struct FRapidIterationReader
	{
		TArray<UNiagaraScript*> Scripts;
		FString EmitterName;
		FString ModuleName;

		template<typename T>
		TOptional<T> Read(const TCHAR* InputName, const FNiagaraTypeDefinition& Type) const
		{
			const FString KeyStr = FString::Printf(TEXT("Constants.%s.%s.%s"), *EmitterName, *ModuleName, InputName);
			const FNiagaraVariable Var(Type, FName(*KeyStr));
			for (UNiagaraScript* Script : Scripts)
			{
				if (Script == nullptr)
				{
					continue;
				}
				const int32 Offset = Script->RapidIterationParameters.IndexOf(Var);
				if (Offset != INDEX_NONE)
				{
					return TOptional<T>(Script->RapidIterationParameters.GetParameterValueFromOffset<T>(Offset));
				}
			}
			return TOptional<T>();
		}

		TOptional<float>        ReadFloat(const TCHAR* In) const { return Read<float>(In, FNiagaraTypeDefinition::GetFloatDef()); }
		TOptional<int32>        ReadInt(const TCHAR* In)   const { return Read<int32>(In, FNiagaraTypeDefinition::GetIntDef()); }
		TOptional<FVector3f>    ReadVec3(const TCHAR* In)  const { return Read<FVector3f>(In, FNiagaraTypeDefinition::GetVec3Def()); }
		TOptional<FVector2f>    ReadVec2(const TCHAR* In)  const { return Read<FVector2f>(In, FNiagaraTypeDefinition::GetVec2Def()); }
		TOptional<FLinearColor> ReadColor(const TCHAR* In) const { return Read<FLinearColor>(In, FNiagaraTypeDefinition::GetColorDef()); }
	};

	// Reads a float field as constant or uniform range (Min/Max); range wins.
	static bool ReadRangeOrConstant(const FRapidIterationReader& Reader, const TCHAR* Name, const TCHAR* MinName, const TCHAR* MaxName, FNiagaraDistributionRangeFloat& Out)
	{
		// Range wins; the constant key lingers as the inactive-mode default.
		const TOptional<float> MinV = Reader.ReadFloat(MinName);
		const TOptional<float> MaxV = Reader.ReadFloat(MaxName);
		if (MinV.IsSet() && MaxV.IsSet()) { Out.InitRange(*MinV, *MaxV); return true; }
		if (TOptional<float> C = Reader.ReadFloat(Name)) { Out.InitConstant(*C); return true; }
		return false;
	}

	// Vector3 variant for "uniform" scalar inputs: a single float maps to FVector3f(s,s,s).
	static bool ReadUniformRangeOrConstantVec3(const FRapidIterationReader& Reader, const TCHAR* Name, const TCHAR* MinName, const TCHAR* MaxName, FNiagaraDistributionRangeVector3& Out)
	{
		// Range wins; the constant key is the inactive-mode default.
		const TOptional<float> MinV = Reader.ReadFloat(MinName);
		const TOptional<float> MaxV = Reader.ReadFloat(MaxName);
		if (MinV.IsSet() && MaxV.IsSet()) { Out.InitRange(FVector3f(*MinV), FVector3f(*MaxV)); return true; }
		if (TOptional<float> C = Reader.ReadFloat(Name)) { Out.InitConstant(FVector3f(*C)); return true; }
		return false;
	}

	// Defined below with the Scale mappers; used earlier by MapDynamicMaterialParameters.
	static UNiagaraDataInterface* FindCurveDataInterfaceViaDynamicInput(UNiagaraNodeFunctionCall& ModuleNode, const TCHAR* ModuleInputName, const TCHAR* DataInputName);
	static UNiagaraNodeFunctionCall* GetDynamicInputNode(UNiagaraNodeFunctionCall& Node, const TCHAR* InputName);
	static UNiagaraDataInterfaceCurve* FindBroadcastCurveViaVectorFromFloat(UNiagaraNodeFunctionCall& Node, const TCHAR* InputName);
	static bool ReadLifetimeInput(const FRapidIterationReader& Reader, UNiagaraNodeFunctionCall& Node, FNiagaraDistributionRangeFloat& Out);
	static bool ReadSpawnTimeInput(const FRapidIterationReader& Reader, UNiagaraNodeFunctionCall& Node, FNiagaraDistributionRangeFloat& Out);

	// Reads an enum/static-switch input from the override pin (not in RapidIterationParameters).
	static TOptional<int32> ReadEnumFromOverridePin(UNiagaraNodeFunctionCall& ModuleNode, const TCHAR* InputName)
	{
		const FNiagaraParameterHandle ModuleHandle = FNiagaraParameterHandle::CreateModuleParameterHandle(FName(InputName));
		const FNiagaraParameterHandle AliasedHandle = FNiagaraParameterHandle::CreateAliasedModuleParameterHandle(ModuleHandle, &ModuleNode);
		if (UEdGraphPin* OverridePin = FNiagaraStackGraphUtilities::GetStackFunctionInputOverridePin(ModuleNode, AliasedHandle))
		{
			const FNiagaraVariable Var = UEdGraphSchema_Niagara::PinToNiagaraVariable(OverridePin, true);
			if (Var.IsDataAllocated())
			{
				return TOptional<int32>(Var.GetValue<int32>());
			}
		}
		return TOptional<int32>();
	}

	// EmitterState lifecycle, emitter self-managed (bIgnoreSystemState); returns fields transferred.
	static ENiagaraLoopBehavior RemapLoopBehavior(int32 StatefulValue)
	{
		// Stateful (ENiagara_EmitterStateOptions): Infinite=0, Once=1, Multiple=2.
		// Stateless (ENiagaraLoopBehavior):         Infinite=0, Multiple=1, Once=2.
		switch (StatefulValue)
		{
			case 1:  return ENiagaraLoopBehavior::Once;
			case 2:  return ENiagaraLoopBehavior::Multiple;
			default: return ENiagaraLoopBehavior::Infinite;
		}
	}
	static ENiagaraLoopDurationMode RemapLoopDurationMode(int32 StatefulValue)
	{
		// Stateful (ENiagara_InfiniteLoopDuration): Infinite=0, Fixed=1.
		// Stateless (ENiagaraLoopDurationMode):     Fixed=0, Infinite=1.  (Inverted.)
		return StatefulValue == 0 ? ENiagaraLoopDurationMode::Infinite : ENiagaraLoopDurationMode::Fixed;
	}
	static ENiagaraEmitterInactiveResponse RemapInactiveResponse(int32 StatefulValue)
	{
		// Complete=0, Kill=1 match both sides. Stateful Continue=2 has no stateless equivalent -> Complete.
		return StatefulValue == 1 ? ENiagaraEmitterInactiveResponse::Kill : ENiagaraEmitterInactiveResponse::Complete;
	}

	static int32 MapEmitterStateFromModule(const FRapidIterationReader& Reader, UNiagaraNodeFunctionCall& EmitterStateNode, FNiagaraEmitterStateData& OutState)
	{
		int32 FieldsTransferred = 0;

		// Enum/mode inputs come from the override pin; UserDefinedEnum order differs, so remap.
		if (TOptional<int32> V = ReadEnumFromOverridePin(EmitterStateNode, TEXT("Loop Behavior")))      { OutState.LoopBehavior = RemapLoopBehavior(*V); ++FieldsTransferred; }
		if (TOptional<int32> V = ReadEnumFromOverridePin(EmitterStateNode, TEXT("Inactive Response")))  { OutState.InactiveResponse = RemapInactiveResponse(*V); ++FieldsTransferred; }
		if (TOptional<int32> V = ReadEnumFromOverridePin(EmitterStateNode, TEXT("Loop Duration Mode"))) { OutState.LoopDurationMode = RemapLoopDurationMode(*V); ++FieldsTransferred; }

		// Scalar/range inputs live in RapidIterationParameters.
		if (TOptional<float> V = Reader.ReadFloat(TEXT("Loop Duration")))    { OutState.LoopDuration.InitConstant(*V); ++FieldsTransferred; }
		if (TOptional<int32> V = Reader.ReadInt(TEXT("Loop Count")))         { OutState.LoopCount = *V; ++FieldsTransferred; }
		if (TOptional<float> V = Reader.ReadFloat(TEXT("Loop Delay")))       { OutState.LoopDelay.InitConstant(*V); OutState.bLoopDelayEnabled = true; ++FieldsTransferred; }

		// Once needs a Fixed duration; force Fixed only when a real duration exists.
		if (OutState.LoopBehavior == ENiagaraLoopBehavior::Once && OutState.LoopDuration.Max > 0.0f)
		{
			OutState.LoopDurationMode = ENiagaraLoopDurationMode::Fixed;
		}

		return FieldsTransferred;
	}

	// EmitterState lifecycle baked from the authoritative system state (bIgnoreSystemState == false).
	static int32 MapEmitterStateFromSystem(const UNiagaraSystem& System, FNiagaraEmitterStateData& OutState)
	{
		const FNiagaraSystemStateData& SystemState = System.GetSystemStateData();

		int32 N = 6; // six unconditional assignments below; +1 if LoopDurationMode is set
		OutState.LoopBehavior      = SystemState.LoopBehavior;
		OutState.LoopCount         = SystemState.LoopCount;
		OutState.LoopDuration      = SystemState.LoopDuration;
		OutState.LoopDelay         = SystemState.LoopDelay;
		OutState.bLoopDelayEnabled = SystemState.bLoopDelayEnabled;
		// System has no LoopDurationMode; use Fixed when a real duration exists (or for Once).
		if (SystemState.LoopDuration.Max > 0.0f || OutState.LoopBehavior == ENiagaraLoopBehavior::Once)
		{
			OutState.LoopDurationMode = ENiagaraLoopDurationMode::Fixed;
			++N;
		}
		// Inactive-response enums share value ordering (Complete=0, Kill=1).
		OutState.InactiveResponse  = static_cast<ENiagaraEmitterInactiveResponse>(static_cast<uint8>(SystemState.InactiveResponse));

		return N;
	}

	// Flat constant-input mappers: read one RI input into one distribution field; return fields transferred.
	static int32 MapGravityForce(const FRapidIterationReader& Reader, UNiagaraNodeFunctionCall& Node, UNiagaraStatelessModule_GravityForce& Module)
	{
		int32 N = 0;
		if (TOptional<FVector3f> V = Reader.ReadVec3(TEXT("Gravity"))) { Module.GravityDistribution.InitConstant(*V); ++N; }
#if WITH_EDITORONLY_DATA
		// VectorFromCurve dynamic input -> bake X/Y/Z curves into the distribution.
		else if (UNiagaraDataInterfaceVectorCurve* VectorDI = Cast<UNiagaraDataInterfaceVectorCurve>(FindCurveDataInterfaceViaDynamicInput(Node, TEXT("Gravity"), TEXT("VectorCurve"))))
		{
			Module.GravityDistribution.Mode = ENiagaraDistributionMode::NonUniformCurve;
			Module.GravityDistribution.ChannelCurves = { VectorDI->XCurve, VectorDI->YCurve, VectorDI->ZCurve };
			Module.GravityDistribution.UpdateValuesFromDistribution();
			++N;
		}
		else if (UNiagaraDataInterfaceCurve* FloatDI = FindBroadcastCurveViaVectorFromFloat(Node, TEXT("Gravity")))
		{
			Module.GravityDistribution.Mode = ENiagaraDistributionMode::UniformCurve;
			Module.GravityDistribution.ChannelCurves = { FloatDI->Curve };
			Module.GravityDistribution.UpdateValuesFromDistribution();
			++N;
		}
#endif
		return N;
	}
	static int32 MapDrag(const FRapidIterationReader& Reader, UNiagaraStatelessModule_Drag& Module)
	{
		int32 N = 0;
		if (TOptional<float> V = Reader.ReadFloat(TEXT("Drag"))) { Module.DragDistribution.InitConstant(*V); ++N; }
		return N;
	}
	static int32 MapCameraOffset(const FRapidIterationReader& Reader, UNiagaraNodeFunctionCall& Node, UNiagaraStatelessModule_CameraOffset& Module)
	{
		int32 N = 0;
		if (TOptional<float> V = Reader.ReadFloat(TEXT("Camera Offset Amount"))) { Module.CameraOffsetDistribution.InitConstant(*V); ++N; }
#if WITH_EDITORONLY_DATA
		// FloatFromCurve dynamic input -> bake curve via DistributionFloat::InitCurve.
		else if (UNiagaraDataInterfaceCurve* CurveDI = Cast<UNiagaraDataInterfaceCurve>(FindCurveDataInterfaceViaDynamicInput(Node, TEXT("Camera Offset Amount"), TEXT("FloatCurve"))))
		{
			Module.CameraOffsetDistribution.InitCurve(CurveDI->Curve.GetConstRefOfKeys());
			++N;
		}
#endif
		return N;
	}
	static int32 MapAccelerationForce(const FRapidIterationReader& Reader, UNiagaraNodeFunctionCall& Node, UNiagaraStatelessModule_AccelerationForce& Module)
	{
		int32 N = 0;
		if (TOptional<FVector3f> V = Reader.ReadVec3(TEXT("Acceleration"))) { Module.AccelerationDistribution.InitConstant(*V); ++N; }
#if WITH_EDITORONLY_DATA
		else if (UNiagaraDataInterfaceVectorCurve* VectorDI = Cast<UNiagaraDataInterfaceVectorCurve>(FindCurveDataInterfaceViaDynamicInput(Node, TEXT("Acceleration"), TEXT("VectorCurve"))))
		{
			Module.AccelerationDistribution.Mode = ENiagaraDistributionMode::NonUniformCurve;
			Module.AccelerationDistribution.ChannelCurves = { VectorDI->XCurve, VectorDI->YCurve, VectorDI->ZCurve };
			Module.AccelerationDistribution.UpdateValuesFromDistribution();
			++N;
		}
		else if (UNiagaraDataInterfaceCurve* FloatDI = FindBroadcastCurveViaVectorFromFloat(Node, TEXT("Acceleration")))
		{
			Module.AccelerationDistribution.Mode = ENiagaraDistributionMode::UniformCurve;
			Module.AccelerationDistribution.ChannelCurves = { FloatDI->Curve };
			Module.AccelerationDistribution.UpdateValuesFromDistribution();
			++N;
		}
#endif
		return N;
	}

	// InitializeParticle. Uniform scalars expand to vectors (sprite size, mesh scale).
	static int32 MapInitializeParticle(const FRapidIterationReader& Reader, UNiagaraNodeFunctionCall& Node,
		UNiagaraStatelessModule_InitializeParticle& Module, TArray<FString>& Warnings)
	{
		int32 N = 0;
		if (ReadLifetimeInput(Reader, Node, Module.LifetimeDistribution)) { ++N; }
		else { Warnings.Add(TEXT("Initialize Particle.Lifetime: unsupported or unresolved active input; the Lightweight default was retained.")); }
		if (ReadRangeOrConstant(Reader, TEXT("Mass"), TEXT("Mass Min"), TEXT("Mass Max"), Module.MassDistribution)) { ++N; }
		// Uniform scalar -> Vector3 distribution (constant or range).
		if (ReadUniformRangeOrConstantVec3(Reader, TEXT("Mesh Uniform Scale"), TEXT("Mesh Uniform Scale Min"), TEXT("Mesh Uniform Scale Max"), Module.MeshScaleDistribution)) { ++N; }
		// Color and Sprite Size: constant only for now (Vector2/Color lack range setters here).
		if (TOptional<FLinearColor> V = Reader.ReadColor(TEXT("Color")))        { Module.ColorDistribution.InitConstant(*V); ++N; }
		if (TOptional<float> V = Reader.ReadFloat(TEXT("Uniform Sprite Size"))) { Module.SpriteSizeDistribution.InitConstant(FVector2f(*V, *V)); ++N; }
		return N;
	}

	// SpawnBurst -> Burst SpawnInfo, SpawnRate -> Rate SpawnInfo.
	static int32 MapSpawnInfo(const FRapidIterationReader& Reader, UNiagaraNodeFunctionCall& Node, const FString& ScriptName, FNiagaraStatelessSpawnInfo& OutSpawn)
	{
		int32 N = 0;
		const bool bIsRate = ScriptName.Contains(TEXT("SpawnRate"));

		if (bIsRate)
		{
			OutSpawn.Type = ENiagaraStatelessSpawnInfoType::Rate;
			if (TOptional<float> V = Reader.ReadFloat(TEXT("SpawnRate")))      { OutSpawn.Rate.InitConstant(*V); ++N; }
			else if (TOptional<float> V2 = Reader.ReadFloat(TEXT("Spawn Rate"))) { OutSpawn.Rate.InitConstant(*V2); ++N; }
		}
		else
		{
			OutSpawn.Type = ENiagaraStatelessSpawnInfoType::Burst;
			if (TOptional<int32> V = Reader.ReadInt(TEXT("Spawn Count"))) { OutSpawn.Amount.InitConstant(*V); ++N; }
			if (ReadSpawnTimeInput(Reader, Node, OutSpawn.SpawnTime)) { ++N; }
		}

		// Shared optional inputs.
		if (TOptional<float> V = Reader.ReadFloat(TEXT("Spawn Probability")))
		{
			OutSpawn.SpawnProbability.InitConstant(*V);
			OutSpawn.bSpawnProbabilityEnabled = true;
			++N;
		}
		if (TOptional<int32> V = Reader.ReadInt(TEXT("Loop Count Limit")))
		{
			OutSpawn.LoopCountLimit.InitConstant(*V);
			OutSpawn.bLoopCountLimitEnabled = true;
			++N;
		}

		OutSpawn.bEnabled = true;
		return N;
	}

	static UEdGraphPin* GetInputPin(UNiagaraNodeFunctionCall& Node, const TCHAR* Name)
	{
		const FNiagaraParameterHandle Handle = FNiagaraParameterHandle::CreateAliasedModuleParameterHandle(
			FNiagaraParameterHandle::CreateModuleParameterHandle(FName(Name)), &Node);
		if (UEdGraphPin* Pin = FNiagaraStackGraphUtilities::GetStackFunctionInputOverridePin(Node, Handle)) { return Pin; }
		if (UEdGraphPin* Pin = Node.FindPin(FName(Name), EGPD_Input)) { return Pin; }
		return Node.FindPin(FName(*(FString(TEXT("Module.")) + Name)), EGPD_Input);
	}

	template<typename T>
	static TOptional<T> ReadInputDefault(UNiagaraNodeFunctionCall& Node, const TCHAR* Name, const FNiagaraTypeDefinition& Type)
	{
		UNiagaraGraph* Graph = Node.GetCalledGraph();
		const FName InputName(*(FString(TEXT("Module.")) + Name));
		const UNiagaraScriptVariable* Metadata = Graph ? Graph->GetScriptVariable(InputName) : nullptr;
		if (!Metadata || (Metadata->DefaultMode != ENiagaraDefaultMode::Value && Metadata->DefaultMode != ENiagaraDefaultMode::Custom))
		{
			return {};
		}

		// The compiler consumes graph defaults, not the script variable's cached default bytes.
		// Niagara's default-pin lookup is not exported; accept only agreeing, unlinked literals.
		TOptional<T> Result;
		for (const UEdGraphNode* GraphNode : Graph->Nodes)
		{
			if (GraphNode->GetClass()->GetFName() != TEXT("NiagaraNodeParameterMapGet")) { continue; }
			const FMapProperty* Pairs = FindFProperty<FMapProperty>(GraphNode->GetClass(), TEXT("PinOutputToPinDefaultPersistentId"));
			const FStructProperty* Key = Pairs ? CastField<FStructProperty>(Pairs->KeyProp) : nullptr;
			const FStructProperty* Value = Pairs ? CastField<FStructProperty>(Pairs->ValueProp) : nullptr;
			if (!Key || !Value || Key->Struct != TBaseStructure<FGuid>::Get() || Value->Struct != TBaseStructure<FGuid>::Get()) { return {}; }
			const TMap<FGuid, FGuid>& Map = *Pairs->ContainerPtrToValuePtr<TMap<FGuid, FGuid>>(GraphNode);
			for (const UEdGraphPin* OutputPin : GraphNode->Pins)
			{
				if (OutputPin->Direction != EGPD_Output || OutputPin->PinName != InputName) { continue; }
				const FGuid* DefaultId = Map.Find(OutputPin->PersistentGuid);
				if (!DefaultId) { return {}; }
				UEdGraphPin* const* DefaultPin = GraphNode->Pins.FindByPredicate([DefaultId](const UEdGraphPin* Pin)
				{
					return Pin->Direction == EGPD_Input && Pin->PersistentGuid == *DefaultId;
				});
				if (!DefaultPin || !(*DefaultPin)->LinkedTo.IsEmpty()) { return {}; }
				const FNiagaraVariable Literal = UEdGraphSchema_Niagara::PinToNiagaraVariable(*DefaultPin, true);
				if (Literal.GetType() != Type || !Literal.IsDataAllocated() || Literal.GetSizeInBytes() != sizeof(T)) { return {}; }
				if (Result.IsSet() && FMemory::Memcmp(&Result.GetValue(), Literal.GetData(), sizeof(T)) != 0) { return {}; }
				Result = Literal.GetValue<T>();
			}
		}
		return Result;
	}

	template<typename T>
	static TOptional<T> ReadInputConstant(const FRapidIterationReader& Reader, UNiagaraNodeFunctionCall& Node,
		const TCHAR* Name, const FNiagaraTypeDefinition& Type)
	{
		UEdGraphPin* Pin = GetInputPin(Node, Name);
		// A connected graph always takes precedence over a stale parent RI constant.
		if (Pin && !Pin->LinkedTo.IsEmpty()) { return {}; }
		FRapidIterationReader Local = Reader;
		Local.ModuleName = Node.GetFunctionName();
		if (TOptional<T> Value = Local.Read<T>(Name, Type)) { return Value; }
		if (Pin)
		{
			const FNiagaraVariable Value = UEdGraphSchema_Niagara::PinToNiagaraVariable(Pin, true);
			if (Value.GetType() == Type && Value.IsDataAllocated()) { return Value.GetValue<T>(); }
			return {};
		}
		return ReadInputDefault<T>(Node, Name, Type);
	}

	static bool IsStockInput(const UNiagaraNodeFunctionCall& Node, const TCHAR* Name, const TCHAR* Directory)
	{
		return Node.FunctionScript && Node.FunctionScript->GetName() == Name &&
			Node.FunctionScript->GetPathName().StartsWith(Directory);
	}

	static bool ReadFloatInput(const FRapidIterationReader& Reader, UNiagaraNodeFunctionCall& Node, const TCHAR* Name,
		FNiagaraDistributionRangeFloat& Out, int32 Depth = 0)
	{
		if (Depth > 4) { return false; }
		if (UNiagaraNodeFunctionCall* Dynamic = GetDynamicInputNode(Node, Name))
		{
			if (IsStockInput(*Dynamic, TEXT("RandomRangeFloat"), TEXT("/Niagara/DynamicInputs/UniformRange/")))
			{
				const TOptional<float> Min = ReadInputConstant<float>(Reader, *Dynamic, TEXT("Minimum"), FNiagaraTypeDefinition::GetFloatDef());
				const TOptional<float> Max = ReadInputConstant<float>(Reader, *Dynamic, TEXT("Maximum"), FNiagaraTypeDefinition::GetFloatDef());
				if (!Min.IsSet() || !Max.IsSet() || !FMath::IsFinite(*Min) || !FMath::IsFinite(*Max)) { return false; }
				// The stock input accepts its bounds in either order; a Lightweight range needs them ordered.
				Out.InitRange(FMath::Min(*Min, *Max), FMath::Max(*Min, *Max));
				return true;
			}
			if (IsStockInput(*Dynamic, TEXT("Multiply_Float"), TEXT("/Niagara/DynamicInputs/Multiply/")))
			{
				FNiagaraDistributionRangeFloat A, B;
				if (!ReadFloatInput(Reader, *Dynamic, TEXT("A"), A, Depth + 1) || !ReadFloatInput(Reader, *Dynamic, TEXT("B"), B, Depth + 1) ||
					(!A.IsConstant() && !B.IsConstant())) { return false; }
				const float Min = A.Min * B.Min, Max = A.Max * B.Max;
				if (!FMath::IsFinite(Min) || !FMath::IsFinite(Max)) { return false; }
				if (A.IsRange() || B.IsRange()) { Out.InitRange(Min, Max); }
				else { Out.InitConstant(Min); }
				return true;
			}
			return false;
		}
		if (TOptional<float> Value = ReadInputConstant<float>(Reader, Node, Name, FNiagaraTypeDefinition::GetFloatDef()); Value.IsSet() && FMath::IsFinite(*Value))
		{
			Out.InitConstant(*Value);
			return true;
		}
		return false;
	}

	// A User, System or parameter collection parameter linked to the input becomes a binding; otherwise a constant or stock random range.
	static bool ReadSpawnTimeInput(const FRapidIterationReader& Reader, UNiagaraNodeFunctionCall& Node, FNiagaraDistributionRangeFloat& Out)
	{
		const UEdGraphPin* Pin = GetInputPin(Node, TEXT("Spawn Time"));
		const UEdGraphPin* LinkedPin = Pin && Pin->LinkedTo.Num() == 1 ? Pin->LinkedTo[0] : nullptr;
		if (LinkedPin && LinkedPin->GetOwningNode()->GetClass()->GetFName() == TEXT("NiagaraNodeParameterMapGet"))
		{
			const FNiagaraVariable Parameter = UEdGraphSchema_Niagara::PinToNiagaraVariable(LinkedPin);
			const bool bBindableNamespace = Parameter.IsInNameSpace(FNiagaraConstants::UserNamespaceString) || Parameter.IsInNameSpace(FNiagaraConstants::SystemNamespaceString) || Parameter.IsInNameSpace(FNiagaraConstants::ParameterCollectionNamespaceString);
			if (Parameter.GetType() != FNiagaraTypeDefinition::GetFloatDef() || !bBindableNamespace)
			{
				return false;
			}
			Out.Mode = ENiagaraDistributionMode::Binding;
			Out.ParameterBinding = Parameter;
			return true;
		}
		return ReadFloatInput(Reader, Node, TEXT("Spawn Time"), Out) && Out.Min >= 0.0f;
	}

	static bool ReadLifetimeInput(const FRapidIterationReader& Reader, UNiagaraNodeFunctionCall& Node, FNiagaraDistributionRangeFloat& Out)
	{
		UEdGraphPin* ModePin = GetInputPin(Node, TEXT("Lifetime Mode"));
		UNiagaraGraph* Graph = Node.GetCalledGraph();
		const UNiagaraScriptVariable* ModeMetadata = Graph ? Graph->GetScriptVariable(TEXT("Module.Lifetime Mode")) : nullptr;
		if (!ModeMetadata && Graph) { ModeMetadata = Graph->GetScriptVariable(TEXT("Lifetime Mode")); }
		if (ModePin || ModeMetadata)
		{
			const FNiagaraTypeDefinition Type = ModePin ? UEdGraphSchema_Niagara::PinToTypeDefinition(ModePin) : ModeMetadata->Variable.GetType();
			const UEnum* Enum = Type.GetEnum();
			const TOptional<int32> Mode = ReadInputConstant<int32>(Reader, Node, TEXT("Lifetime Mode"), Type);
			if (!Enum || !Mode.IsSet())
			{
				return false;
			}
			const FString ModeName = Enum->GetDisplayNameTextByValue(*Mode).BuildSourceString();
			// Inactive Min/Max and direct-value RI entries can survive a mode change.
			if (ModeName == TEXT("Random"))
			{
				const TOptional<float> Min = ReadInputConstant<float>(Reader, Node, TEXT("Lifetime Min"), FNiagaraTypeDefinition::GetFloatDef());
				const TOptional<float> Max = ReadInputConstant<float>(Reader, Node, TEXT("Lifetime Max"), FNiagaraTypeDefinition::GetFloatDef());
				if (!Min.IsSet() || !Max.IsSet() || !FMath::IsFinite(*Min) || !FMath::IsFinite(*Max))
				{
					return false;
				}
				Out.InitRange(*Min, *Max);
				return true;
			}
			if (ModeName != TEXT("Direct Set"))
			{
				return false;
			}
		}
		return ReadFloatInput(Reader, Node, TEXT("Lifetime"), Out);
	}

	static bool ReadVectorInput(const FRapidIterationReader& Reader, UNiagaraNodeFunctionCall& Node, const TCHAR* Name,
		FNiagaraDistributionRangeVector3& Out)
	{
		if (UNiagaraNodeFunctionCall* Dynamic = GetDynamicInputNode(Node, Name))
		{
			if (IsStockInput(*Dynamic, TEXT("RandomRangeVector"), TEXT("/Niagara/DynamicInputs/UniformRange/")))
			{
				const TOptional<FVector3f> Min = ReadInputConstant<FVector3f>(Reader, *Dynamic, TEXT("Minimum"), FNiagaraTypeDefinition::GetVec3Def());
				const TOptional<FVector3f> Max = ReadInputConstant<FVector3f>(Reader, *Dynamic, TEXT("Maximum"), FNiagaraTypeDefinition::GetVec3Def());
				if (!Min.IsSet() || !Max.IsSet() || Min->ContainsNaN() || Max->ContainsNaN()) { return false; }
				Out.InitRange(*Min, *Max);
				return true;
			}
			if (IsStockInput(*Dynamic, TEXT("VectorFromFloat"), TEXT("/Niagara/DynamicInputs/TypeConversions/")))
			{
				FNiagaraDistributionRangeFloat Scalar;
				if (!ReadFloatInput(Reader, *Dynamic, TEXT("Value"), Scalar)) { return false; }
				if (Scalar.IsRange())
				{
					Out.InitRange(FVector3f(Scalar.Min), FVector3f(Scalar.Max));
					Out.Mode = ENiagaraDistributionMode::UniformRange;
					Out.ChannelConstantsAndRanges = { Scalar.Min, Scalar.Max };
				}
				else { Out.InitConstant(FVector3f(Scalar.Min)); }
				return true;
			}
			return false;
		}
		if (TOptional<FVector3f> Value = ReadInputConstant<FVector3f>(Reader, Node, Name, FNiagaraTypeDefinition::GetVec3Def()); Value.IsSet() && !Value->ContainsNaN())
		{
			Out.InitConstant(*Value);
			return true;
		}
		return false;
	}

	// AddVelocity: read Velocity Mode (same order as ENSM_VelocityType) then the active mode's values.
	static int32 MapAddVelocity(const FRapidIterationReader& Reader, UNiagaraNodeFunctionCall& VelocityNode, UNiagaraStatelessModule_AddVelocity& Module, TArray<FString>& Warnings)
	{
		int32 N = 0;

		// Default to Linear if the mode input isn't overridden.
		int32 ModeValue = 0;
		if (TOptional<int32> ModeOpt = ReadEnumFromOverridePin(VelocityNode, TEXT("Velocity Mode")))
		{
			ModeValue = *ModeOpt;
		}
		Module.VelocityType = static_cast<ENSM_VelocityType>(ModeValue);

		switch (Module.VelocityType)
		{
			case ENSM_VelocityType::Linear:
			{
				if (ReadVectorInput(Reader, VelocityNode, TEXT("Velocity"), Module.LinearVelocityDistribution)) { ++N; }
				else { Warnings.Add(TEXT("Add Velocity.Velocity: unsupported input graph; a stale constant was not substituted.")); }
				// Velocity Speed belongs to radial/cone modes, not the linear vector input.
				break;
			}
			case ENSM_VelocityType::FromPoint:
			{
				if (ReadFloatInput(Reader, VelocityNode, TEXT("Velocity Speed"), Module.PointVelocityDistribution)) { ++N; }
				else { Warnings.Add(TEXT("Add Velocity.Velocity Speed: unsupported input graph; random/bound data was not collapsed to a constant.")); }
				// Origin is linked to SimulationPosition; Origin Offset -> PointOrigin.
				if (TOptional<FVector3f> O = Reader.ReadVec3(TEXT("Origin Offset"))) { Module.PointOrigin.InitConstant(*O); ++N; }
				break;
			}
			case ENSM_VelocityType::InCone:
			{
				// Match stateful In-Cone default behavior (direction-based cone, not rotation-based).
				Module.ConeRotationType = ENSM_ConeRotationType::Direction;
				if (ReadFloatInput(Reader, VelocityNode, TEXT("Velocity Speed"), Module.ConeVelocityDistribution)) { ++N; }
				else { Warnings.Add(TEXT("Add Velocity.Velocity Speed: unsupported input graph; random/bound data was not collapsed to a constant.")); }
				if (TOptional<FVector3f> Axis = Reader.ReadVec3(TEXT("Cone Axis")))      { Module.ConeDirection.InitConstant(*Axis); ++N; }
				if (TOptional<float> Angle = Reader.ReadFloat(TEXT("Cone Angle")))       { Module.ConeAngle = *Angle; ++N; }
				if (TOptional<float> Inner = Reader.ReadFloat(TEXT("Inner Cone Angle"))) { Module.InnerCone = *Inner; ++N; }
				break;
			}
			default:
				break;
		}

		return N;
	}

	// DynamicMaterialParameters: 'Index <P> Param <N>' -> ParameterP X/Y/Z/W.
	static int32 MapDynamicMaterialParameters(const FRapidIterationReader& Reader, UNiagaraNodeFunctionCall& Node, UNiagaraStatelessModule_DynamicMaterialParameters& Module)
	{
		int32 N = 0;
		FNiagaraStatelessDynamicParameterSet* ParamSets[4] = { &Module.Parameter0, &Module.Parameter1, &Module.Parameter2, &Module.Parameter3 };
		for (int32 ParamIndex = 0; ParamIndex < 4; ++ParamIndex)
		{
			FNiagaraStatelessDynamicParameterSet& Set = *ParamSets[ParamIndex];
			FNiagaraDistributionFloat* Channels[4] = { &Set.XChannelDistribution, &Set.YChannelDistribution, &Set.ZChannelDistribution, &Set.WChannelDistribution };
			const int32 FieldsBeforeSet = N;
			for (int32 ChannelIndex = 0; ChannelIndex < 4; ++ChannelIndex)
			{
				const FString InputName = FString::Printf(TEXT("Index %d Param %d"), ParamIndex, ChannelIndex + 1);
				// Constant channel wins; else bake the FloatFromCurve dynamic input.
				if (TOptional<float> V = Reader.ReadFloat(*InputName))
				{
					Channels[ChannelIndex]->InitConstant(*V);
					++N;
				}
#if WITH_EDITORONLY_DATA
				else if (UNiagaraDataInterfaceCurve* CurveDI = Cast<UNiagaraDataInterfaceCurve>(FindCurveDataInterfaceViaDynamicInput(Node, *InputName, TEXT("FloatCurve"))))
				{
					Channels[ChannelIndex]->InitCurve(CurveDI->Curve.GetConstRefOfKeys());
					++N;
				}
#endif
			}

			// Enable a set only when a channel transferred (set 0 defaults enabled).
			if (N > FieldsBeforeSet)
			{
				switch (ParamIndex)
				{
					case 0: Module.bParameter0Enabled = true; break;
					case 1: Module.bParameter1Enabled = true; break;
					case 2: Module.bParameter2Enabled = true; break;
					case 3: Module.bParameter3Enabled = true; break;
					default: break;
				}
			}
		}
		return N;
	}

	// Walks a curve module input to its driving curve DI (or null).
	static UNiagaraDataInterface* FindModuleInputDataInterface(UNiagaraNodeFunctionCall& ModuleNode, const TCHAR* ModuleInputName)
	{
		const FNiagaraParameterHandle ModuleHandle = FNiagaraParameterHandle::CreateAliasedModuleParameterHandle(
			FNiagaraParameterHandle::CreateModuleParameterHandle(FName(ModuleInputName)), &ModuleNode);
		UEdGraphPin* InputPin = FNiagaraStackGraphUtilities::GetStackFunctionInputOverridePin(ModuleNode, ModuleHandle);
		if (InputPin == nullptr || InputPin->LinkedTo.Num() != 1 || InputPin->LinkedTo[0] == nullptr)
		{
			return nullptr;
		}
		UNiagaraNodeInput* InputNode = Cast<UNiagaraNodeInput>(InputPin->LinkedTo[0]->GetOwningNode());
		return InputNode != nullptr ? InputNode->GetDataInterface() : nullptr;
	}

	// 2-hop: input -> dynamic-input node -> its data input -> curve DI.
	static UNiagaraDataInterface* FindCurveDataInterfaceViaDynamicInput(UNiagaraNodeFunctionCall& ModuleNode, const TCHAR* ModuleInputName, const TCHAR* DataInputName)
	{
		const FNiagaraParameterHandle ModuleHandle = FNiagaraParameterHandle::CreateAliasedModuleParameterHandle(
			FNiagaraParameterHandle::CreateModuleParameterHandle(FName(ModuleInputName)), &ModuleNode);
		UEdGraphPin* InputPin = FNiagaraStackGraphUtilities::GetStackFunctionInputOverridePin(ModuleNode, ModuleHandle);
		if (InputPin == nullptr || InputPin->LinkedTo.Num() != 1 || InputPin->LinkedTo[0] == nullptr)
		{
			return nullptr;
		}
		UNiagaraNodeFunctionCall* DynamicInputNode = Cast<UNiagaraNodeFunctionCall>(InputPin->LinkedTo[0]->GetOwningNode());
		if (DynamicInputNode == nullptr)
		{
			return nullptr;
		}
		const FNiagaraParameterHandle DataHandle = FNiagaraParameterHandle::CreateAliasedModuleParameterHandle(
			FNiagaraParameterHandle::CreateModuleParameterHandle(FName(DataInputName)), DynamicInputNode);
		UEdGraphPin* DataPin = FNiagaraStackGraphUtilities::GetStackFunctionInputOverridePin(*DynamicInputNode, DataHandle);
		if (DataPin == nullptr || DataPin->LinkedTo.Num() != 1 || DataPin->LinkedTo[0] == nullptr)
		{
			return nullptr;
		}
		UNiagaraNodeInput* InputNode = Cast<UNiagaraNodeInput>(DataPin->LinkedTo[0]->GetOwningNode());
		return InputNode != nullptr ? InputNode->GetDataInterface() : nullptr;
	}

	// ScaleColor: 'Linear Color Curve' -> bake R/G/B/A into the ColorGradient.
	static int32 MapScaleColor(const FRapidIterationReader& Reader, UNiagaraNodeFunctionCall& Node, UNiagaraStatelessModule_ScaleColor& Module)
	{
#if WITH_EDITORONLY_DATA
		// Case 1: a full color curve authored directly on "Linear Color Curve" (1-hop ColorCurve DI).
		if (UNiagaraDataInterfaceColorCurve* ColorDI = Cast<UNiagaraDataInterfaceColorCurve>(FindModuleInputDataInterface(Node, TEXT("Linear Color Curve"))))
		{
			Module.ScaleDistribution.Mode = ENiagaraDistributionMode::ColorGradient;
			Module.ScaleDistribution.ChannelCurves = { ColorDI->RedCurve, ColorDI->GreenCurve, ColorDI->BlueCurve, ColorDI->AlphaCurve };
			Module.ScaleDistribution.UpdateValuesFromDistribution();
			return 1;
		}

		// 'Scale RGB' (constant or broadcast curve) + curved 'Scale Alpha' -> 4-channel gradient.
		UNiagaraDataInterfaceCurve* AlphaDI = Cast<UNiagaraDataInterfaceCurve>(FindCurveDataInterfaceViaDynamicInput(Node, TEXT("Scale Alpha"), TEXT("FloatCurve")));
		UNiagaraDataInterfaceCurve* RgbDI = FindBroadcastCurveViaVectorFromFloat(Node, TEXT("Scale RGB"));
		const TOptional<FVector3f> RGB = Reader.ReadVec3(TEXT("Scale RGB"));
		if (AlphaDI != nullptr || RgbDI != nullptr || RGB.IsSet())
		{
			const FVector3f Rgb = RGB.Get(FVector3f(1.0f, 1.0f, 1.0f));
			const auto MakeFlatCurve = [](float Value)
			{
				FRichCurve Curve;
				Curve.AddKey(0.0f, Value);
				return Curve;
			};
			Module.ScaleDistribution.Mode = ENiagaraDistributionMode::ColorGradient;
			Module.ScaleDistribution.ChannelCurves =
			{
				RgbDI != nullptr ? RgbDI->Curve : MakeFlatCurve(Rgb.X),
				RgbDI != nullptr ? RgbDI->Curve : MakeFlatCurve(Rgb.Y),
				RgbDI != nullptr ? RgbDI->Curve : MakeFlatCurve(Rgb.Z),
				AlphaDI != nullptr ? AlphaDI->Curve : MakeFlatCurve(1.0f)
			};
			Module.ScaleDistribution.UpdateValuesFromDistribution();
			return 1;
		}
#endif
		return 0;
	}

	static UNiagaraNodeFunctionCall* GetDynamicInputNode(UNiagaraNodeFunctionCall& Node, const TCHAR* InputName)
	{
		const FNiagaraParameterHandle Handle = FNiagaraParameterHandle::CreateAliasedModuleParameterHandle(
			FNiagaraParameterHandle::CreateModuleParameterHandle(FName(InputName)), &Node);
		UEdGraphPin* Pin = FNiagaraStackGraphUtilities::GetStackFunctionInputOverridePin(Node, Handle);
		if (Pin == nullptr || Pin->LinkedTo.Num() != 1 || Pin->LinkedTo[0] == nullptr)
		{
			return nullptr;
		}
		return Cast<UNiagaraNodeFunctionCall>(Pin->LinkedTo[0]->GetOwningNode());
	}

	static UNiagaraDataInterfaceCurve* FindBroadcastCurveViaVectorFromFloat(UNiagaraNodeFunctionCall& Node, const TCHAR* InputName)
	{
		UNiagaraNodeFunctionCall* VectorFromFloat = GetDynamicInputNode(Node, InputName);
		if (VectorFromFloat == nullptr || VectorFromFloat->FunctionScript == nullptr || VectorFromFloat->FunctionScript->GetName() != TEXT("VectorFromFloat"))
		{
			return nullptr;
		}
		UNiagaraNodeFunctionCall* FloatFromCurve = GetDynamicInputNode(*VectorFromFloat, TEXT("Value"));
		if (FloatFromCurve == nullptr || FloatFromCurve->FunctionScript == nullptr || FloatFromCurve->FunctionScript->GetName() != TEXT("FloatFromCurve"))
		{
			return nullptr;
		}
		return Cast<UNiagaraDataInterfaceCurve>(FindModuleInputDataInterface(*FloatFromCurve, TEXT("FloatCurve")));
	}

	// ScaleMeshSize: 'Scale Factor' VectorCurve -> bake X/Y/Z into NonUniformCurve.
	static int32 MapScaleMeshSize(UNiagaraNodeFunctionCall& Node, UNiagaraStatelessModule_ScaleMeshSize& Module)
	{
#if WITH_EDITORONLY_DATA
		UNiagaraDataInterface* DI = FindCurveDataInterfaceViaDynamicInput(Node, TEXT("Scale Factor"), TEXT("VectorCurve"));
		if (UNiagaraDataInterfaceVectorCurve* VectorDI = Cast<UNiagaraDataInterfaceVectorCurve>(DI))
		{
			Module.ScaleDistribution.Mode = ENiagaraDistributionMode::NonUniformCurve;
			Module.ScaleDistribution.ChannelCurves = { VectorDI->XCurve, VectorDI->YCurve, VectorDI->ZCurve };
			Module.ScaleDistribution.UpdateValuesFromDistribution();
			return 1;
		}
		if (UNiagaraDataInterfaceCurve* FloatDI = FindBroadcastCurveViaVectorFromFloat(Node, TEXT("Scale Factor")))
		{
			Module.ScaleDistribution.Mode = ENiagaraDistributionMode::UniformCurve;
			Module.ScaleDistribution.ChannelCurves = { FloatDI->Curve };
			Module.ScaleDistribution.UpdateValuesFromDistribution();
			return 1;
		}
#endif
		return 0;
	}

	// LightAttributes: nested child inputs hold values; set bApply when transferred.
	static int32 MapLightAttributes(const FRapidIterationReader& Reader, UNiagaraStatelessModule_LightAttributes& Module)
	{
		int32 N = 0;
		// Values live in nested child inputs; set bApply when transferred.
		if (TOptional<float> V = Reader.ReadFloat(TEXT("Light Radius")))          { Module.Radius.InitConstant(*V); Module.bApplyRadius = true; ++N; }
		if (TOptional<float> V = Reader.ReadFloat(TEXT("Light Exponent")))        { Module.FalloffExponent.InitConstant(*V); Module.bApplyFalloffExponent = true; ++N; }
		if (TOptional<float> V = Reader.ReadFloat(TEXT("Diffuse Scale")))         { Module.DiffuseScale.InitConstant(*V); Module.bApplyDiffuseScale = true; ++N; }
		if (TOptional<float> V = Reader.ReadFloat(TEXT("Specular Scale")))        { Module.SpecularScale.InitConstant(*V); Module.bApplySpecularScale = true; ++N; }
		if (TOptional<float> V = Reader.ReadFloat(TEXT("Volumetric Scattering"))) { Module.VolumetricScattering.InitConstant(*V); Module.bApplyVolumetricScattering = true; ++N; }
		return N;
	}

	// ShapeLocation: read 'Shape Primitive' and remap to ENSM_ShapePrimitive.
	static int32 MapShapeLocation(const FRapidIterationReader& Reader, UNiagaraNodeFunctionCall& Node, UNiagaraStatelessModule_ShapeLocation& Module, TArray<FString>& OutWarnings)
	{
		int32 N = 0;
		int32 StatefulShape = 0; // default Sphere if not overridden
		if (TOptional<int32> V = ReadEnumFromOverridePin(Node, TEXT("Shape Primitive"))) { StatefulShape = *V; }

		// 'Shape Primitive' is a condensed index: Box/Plane share 2 ('Box / Plane Mode' disambiguates), Ring is 4.
		switch (StatefulShape)
		{
			case 0: // Sphere
				Module.ShapePrimitive = ENSM_ShapePrimitive::Sphere;
				if (ReadRangeOrConstant(Reader, TEXT("Sphere Radius"), TEXT("Sphere Radius Min"), TEXT("Sphere Radius Max"), Module.SphereRadius)) { ++N; }
				break;
			case 1: // Cylinder
				Module.ShapePrimitive = ENSM_ShapePrimitive::Cylinder;
				if (ReadRangeOrConstant(Reader, TEXT("Cylinder Height"), TEXT("Cylinder Height Min"), TEXT("Cylinder Height Max"), Module.CylinderHeight)) { ++N; }
				if (ReadRangeOrConstant(Reader, TEXT("Cylinder Radius"), TEXT("Cylinder Radius Min"), TEXT("Cylinder Radius Max"), Module.CylinderRadius)) { ++N; }
				if (ReadRangeOrConstant(Reader, TEXT("Cylinder Height Midpoint"), TEXT("Cylinder Height Midpoint Min"), TEXT("Cylinder Height Midpoint Max"), Module.CylinderHeightMidpoint)) { ++N; }
				break;
			case 2: // Box OR Plane, disambiguated by "Box / Plane Mode" (0 = Box, 1 = Plane).
			{
				int32 BoxPlaneMode = 0;
				if (TOptional<int32> M = ReadEnumFromOverridePin(Node, TEXT("Box / Plane Mode"))) { BoxPlaneMode = *M; }
				if (BoxPlaneMode == 1)
				{
					Module.ShapePrimitive = ENSM_ShapePrimitive::Plane;
					// "Plane Size" is a flat Vector2f constant. (Plane Midpoint has no stateless field.)
					if (TOptional<FVector2f> V = Reader.ReadVec2(TEXT("Plane Size"))) { Module.PlaneSize.InitConstant(*V); ++N; }
				}
				else
				{
					Module.ShapePrimitive = ENSM_ShapePrimitive::Box;
					// "Box Size" is a flat Vector3f constant. (Box Midpoint has no stateless field.)
					if (TOptional<FVector3f> V = Reader.ReadVec3(TEXT("Box Size"))) { Module.BoxSize.InitConstant(*V); ++N; }
				}
				break;
			}
			case 4: // Ring
				Module.ShapePrimitive = ENSM_ShapePrimitive::Ring;
				if (ReadRangeOrConstant(Reader, TEXT("Ring Radius"), TEXT("Ring Radius Min"), TEXT("Ring Radius Max"), Module.RingRadius)) { ++N; }
				if (ReadRangeOrConstant(Reader, TEXT("Disc Coverage"), TEXT("Disc Coverage Min"), TEXT("Disc Coverage Max"), Module.DiscCoverage)) { ++N; }
				break;
			default: // Other condensed indices (Torus/Disc/Cone, etc.) have no lightweight mapping yet.
				OutWarnings.Add(FString::Printf(TEXT("ShapeLocation: shape primitive index %d has no lightweight mapping - not transferred."), StatefulShape));
				break;
		}
		return N;
	}

	// Module mapper registry: name token -> stateless class. Add a mapper per module.
}

void FNiagaraLightweightConverter::ConvertToLightweight(FNiagaraSystemViewModel& SystemViewModel, FGuid EmitterHandleId)
{
	UNiagaraSystem& NiagaraSystem = SystemViewModel.GetSystem();

	// Phase 1: find and validate the source emitter.
	FNiagaraEmitterHandle* SourceHandle = nullptr;
	for (int32 Idx = 0; Idx < NiagaraSystem.GetNumEmitters(); ++Idx)
	{
		FNiagaraEmitterHandle& Handle = NiagaraSystem.GetEmitterHandle(Idx);
		if (Handle.GetId() == EmitterHandleId)
		{
			SourceHandle = &Handle;
			break;
		}
	}

	if (SourceHandle == nullptr)
	{
		UE_LOGF(LogNiagaraLightweightConversion, Error, "ConvertToLightweight: Could not find emitter handle.");
		return;
	}

	if (SourceHandle->GetEmitterMode() != ENiagaraEmitterMode::Standard)
	{
		UE_LOGF(LogNiagaraLightweightConversion, Warning, "ConvertToLightweight: Emitter '%ls' is not a standard emitter.", *SourceHandle->GetName().ToString());
		return;
	}

	FVersionedNiagaraEmitterData* EmitterData = SourceHandle->GetEmitterData();
	if (EmitterData == nullptr)
	{
		UE_LOGF(LogNiagaraLightweightConversion, Error, "ConvertToLightweight: No emitter data for '%ls'.", *SourceHandle->GetName().ToString());
		return;
	}

	const FName SourceName = SourceHandle->GetName();
	// Capture the unique name before AddStatelessEmitter (which can dangle SourceHandle); RI keys use it.
	const FString SourceEmitterUniqueName = SourceHandle->GetInstance().Emitter ? SourceHandle->GetInstance().Emitter->GetUniqueEmitterName() : FString();
	TArray<FString> Errors;
	TArray<FString> Warnings;

	// Abort checks: features that lightweight (stateless) emitters cannot represent.
	if (!EmitterData->bLocalSpace)
	{
		Errors.Add(TEXT("Emitter must be in local space for lightweight conversion."));
	}
	if (EmitterData->GetEventHandlers().Num() > 0)
	{
		Errors.Add(TEXT("Event handlers are not supported in lightweight emitters."));
	}
	if (EmitterData->GetSimulationStages().Num() > 0)
	{
		Errors.Add(TEXT("Simulation stages are not supported in lightweight emitters."));
	}
#if WITH_EDITORONLY_DATA
	// Block only if a stack module actually uses a scratch-pad script (its own or inherited).
	if (UNiagaraScriptSource* AbortScriptSource = Cast<UNiagaraScriptSource>(EmitterData->GraphSource))
	{
		if (AbortScriptSource->NodeGraph != nullptr)
		{
			TArray<UNiagaraNodeFunctionCall*> ScratchCheckNodes;
			AbortScriptSource->NodeGraph->GetNodesOfClass<UNiagaraNodeFunctionCall>(ScratchCheckNodes);
			for (UNiagaraNodeFunctionCall* CheckNode : ScratchCheckNodes)
			{
				if (CheckNode == nullptr || CheckNode->FunctionScript == nullptr)
				{
					continue;
				}
				const bool bUsesScratch =
					(EmitterData->ScratchPads != nullptr && EmitterData->ScratchPads->Scripts.Contains(CheckNode->FunctionScript)) ||
					(EmitterData->ParentScratchPads != nullptr && EmitterData->ParentScratchPads->Scripts.Contains(CheckNode->FunctionScript));
				if (bUsesScratch)
				{
					Errors.Add(FString::Printf(TEXT("Scratch pad module '%s' is not supported in lightweight emitters."), *CheckNode->FunctionScript->GetName()));
					break;
				}
			}
		}
	}
#endif

	if (Errors.Num() > 0)
	{
		FString ErrorSummary = FString::Printf(TEXT("Cannot convert '%s' to lightweight:"), *SourceName.ToString());
		for (const FString& Error : Errors)
		{
			ErrorSummary += FString::Printf(TEXT("\n  - %s"), *Error);
			UE_LOGF(LogNiagaraLightweightConversion, Error, "ConvertToLightweight: %ls", *Error);
		}

		FNotificationInfo ErrorNotification(FText::FromString(ErrorSummary));
		ErrorNotification.ExpireDuration = 6.0f;
		ErrorNotification.bFireAndForget = true;
		ErrorNotification.bUseSuccessFailIcons = true;
		FSlateNotificationManager::Get().AddNotification(ErrorNotification)->SetCompletionState(SNotificationItem::CS_Fail);
		return;
	}

	// Phase 2: create the base lightweight emitter.
	const FScopedTransaction Transaction(LOCTEXT("ConvertToLightweightTransaction", "Convert Emitter to Lightweight"));

	// Compute a unique name from the current handle set (before the new emitter is added).
	TSet<FName> EmitterHandleNames;
	for (const FNiagaraEmitterHandle& Handle : NiagaraSystem.GetEmitterHandles())
	{
		EmitterHandleNames.Add(Handle.GetName());
	}
	const FName NewEmitterName = FNiagaraUtilities::GetUniqueName(FName(*(SourceName.ToString() + TEXT("_Lightweight"))), EmitterHandleNames);

	TSharedPtr<FNiagaraEmitterHandleViewModel> NewViewModel = SystemViewModel.AddStatelessEmitter();
	if (!NewViewModel.IsValid())
	{
		UE_LOGF(LogNiagaraLightweightConversion, Error, "ConvertToLightweight: Failed to create lightweight emitter.");
		return;
	}

	FNiagaraEmitterHandle* NewHandle = NewViewModel->GetEmitterHandle();
	UNiagaraStatelessEmitter* NewStatelessEmitter = NewHandle ? NewHandle->GetStatelessEmitter() : nullptr;
	if (NewHandle == nullptr || NewStatelessEmitter == nullptr)
	{
		UE_LOGF(LogNiagaraLightweightConversion, Error, "ConvertToLightweight: Lightweight emitter setup is incomplete.");
		return;
	}

	// Capture the id; don't deref the raw handle after the later graph resync.
	const FGuid NewHandleId = NewHandle->GetId();

	NewHandle->SetName(NewEmitterName, NiagaraSystem);

	// AddStatelessEmitter may have reallocated the handle array; re-fetch SourceHandle/EmitterData by id.
	SourceHandle = nullptr;
	for (int32 Idx = 0; Idx < NiagaraSystem.GetNumEmitters(); ++Idx)
	{
		FNiagaraEmitterHandle& Handle = NiagaraSystem.GetEmitterHandle(Idx);
		if (Handle.GetId() == EmitterHandleId)
		{
			SourceHandle = &Handle;
			break;
		}
	}
	if (SourceHandle == nullptr)
	{
		UE_LOGF(LogNiagaraLightweightConversion, Error, "ConvertToLightweight: Source emitter handle lost after creation.");
		return;
	}
	EmitterData = SourceHandle->GetEmitterData();
	if (EmitterData == nullptr)
	{
		UE_LOGF(LogNiagaraLightweightConversion, Error, "ConvertToLightweight: Source emitter data lost after creation.");
		return;
	}

	// Phase 2b: copy enabled renderers.
	const TArray<UNiagaraRendererProperties*> DefaultRenderers = NewStatelessEmitter->GetRenderers();

	int32 RenderersConverted = 0;
	for (UNiagaraRendererProperties* SourceRenderer : EmitterData->GetRenderers())
	{
		if (SourceRenderer == nullptr || !SourceRenderer->GetIsEnabled())
		{
			continue;
		}

		UNiagaraRendererProperties* DuplicatedRenderer = Cast<UNiagaraRendererProperties>(StaticDuplicateObject(SourceRenderer, NewStatelessEmitter));
		if (DuplicatedRenderer != nullptr)
		{
			NewStatelessEmitter->AddRenderer(DuplicatedRenderer, FGuid());
			++RenderersConverted;
			UE_LOGF(LogNiagaraLightweightConversion, Log, "ConvertToLightweight: Copied renderer %ls", *DuplicatedRenderer->GetClass()->GetName());
		}
	}

	// If the source contributed renderers, remove the template's defaults by identity. If it had none,
	// keep the template's defaults as a fallback so the emitter is never left without a renderer.
	if (RenderersConverted > 0)
	{
		for (UNiagaraRendererProperties* DefaultRenderer : DefaultRenderers)
		{
			if (DefaultRenderer != nullptr)
			{
				NewStatelessEmitter->RemoveRenderer(DefaultRenderer, FGuid());
			}
		}
	}

	// Phase 2c: translate modules.
	struct FModuleMapping
	{
		const TCHAR* SourceScriptToken;   // substring expected in the source module script name
		const TCHAR* ModuleClassName;     // exact UClass name of the stateless module (no 'U' prefix)
	};
	static const FModuleMapping ModuleMappings[] =
	{
		{ TEXT("InitializeParticle"),         TEXT("NiagaraStatelessModule_InitializeParticle") },
		{ TEXT("ShapeLocation"),              TEXT("NiagaraStatelessModule_ShapeLocation") },
		{ TEXT("AddVelocity"),                TEXT("NiagaraStatelessModule_AddVelocity") },
		{ TEXT("AccelerationForce"),          TEXT("NiagaraStatelessModule_AccelerationForce") },
		{ TEXT("CurlNoise"),                  TEXT("NiagaraStatelessModule_CurlNoiseForce") },
		{ TEXT("Drag"),                       TEXT("NiagaraStatelessModule_Drag") },
		{ TEXT("GravityForce"),               TEXT("NiagaraStatelessModule_GravityForce") },
		{ TEXT("SolveVelocitiesAndForces"),   TEXT("NiagaraStatelessModule_SolveVelocitiesAndForces") },
		{ TEXT("CameraOffset"),               TEXT("NiagaraStatelessModule_CameraOffset") },
		{ TEXT("DynamicMaterialParameters"),  TEXT("NiagaraStatelessModule_DynamicMaterialParameters") },
		{ TEXT("MeshRotationRate"),           TEXT("NiagaraStatelessModule_MeshRotationRate") },
		{ TEXT("ScaleColor"),                 TEXT("NiagaraStatelessModule_ScaleColor") },
		{ TEXT("ScaleSpriteSize"),            TEXT("NiagaraStatelessModule_ScaleSpriteSize") },
		{ TEXT("ScaleMeshSize"),              TEXT("NiagaraStatelessModule_ScaleMeshSize") },
		{ TEXT("SpriteRotationRate"),         TEXT("NiagaraStatelessModule_SpriteRotationRate") },
		{ TEXT("SubUVAnimation"),             TEXT("NiagaraStatelessModule_SubUVAnimation") },
		{ TEXT("Light_Attributes"),           TEXT("NiagaraStatelessModule_LightAttributes") },
	};

	int32 ModulesConverted = 0;
	int32 ModulesSkipped = 0;
	int32 ModulesValuesTransferred = 0;

	UNiagaraScriptSource* ScriptSource = Cast<UNiagaraScriptSource>(EmitterData->GraphSource);
	if (ScriptSource != nullptr && ScriptSource->NodeGraph != nullptr)
	{
		// RI read context: unique name (captured pre-AddStatelessEmitter) + scripts.
		const FString& EmitterUniqueName = SourceEmitterUniqueName;
		TArray<UNiagaraScript*> EmitterScripts;
		EmitterData->GetScripts(EmitterScripts, false);

		// Builds a reader for a specific source module (keyed by its in-graph function name).
		const auto MakeReader = [&EmitterScripts, &EmitterUniqueName](const FString& ModuleName)
		{
			return NiagaraLightweightConversion::FRapidIterationReader{ EmitterScripts, EmitterUniqueName, ModuleName };
		};

		// Map stateless class name -> source module function name for the dispatch pass.
		TMap<FString, UNiagaraNodeFunctionCall*> SourceNodeByModuleClass;

		// The base SystemViewModel.AddStatelessEmitter() created one default SpawnInfo. The first source spawn module
		// reuses it (index 0); additional spawn modules append new SpawnInfos.
		int32 SpawnInfoIndex = 0;

		TArray<UNiagaraNodeFunctionCall*> FunctionCallNodes;
		ScriptSource->NodeGraph->GetNodesOfClass<UNiagaraNodeFunctionCall>(FunctionCallNodes);
		for (UNiagaraNodeFunctionCall* FuncNode : FunctionCallNodes)
		{
			if (FuncNode == nullptr || FuncNode->FunctionScript == nullptr)
			{
				continue;
			}

			// Only stack modules; GetNodesOfClass also returns dynamic-input nodes that could collide on name.
			if (FuncNode->FunctionScript->GetUsage() != ENiagaraScriptUsage::Module)
			{
				continue;
			}

			// Skip modules the user disabled in the source stack (mirrors the disabled-renderer skip).
			const TOptional<bool> bModuleEnabled = FNiagaraStackGraphUtilities::GetModuleIsEnabled(*FuncNode);
			if (bModuleEnabled.IsSet() && !bModuleEnabled.GetValue())
			{
				continue;
			}

			const FString ScriptName = FuncNode->FunctionScript->GetName();

			// Emitter-state module: transfer lifecycle onto the stateless emitter's FNiagaraEmitterStateData.
			if (ScriptName.Contains(TEXT("EmitterState")))
			{
				// Bake lifecycle from the system if authoritative, else read the self-managed module; apply via SetEmitterState.
				int32 Transferred = 0;
				FNiagaraEmitterStateData LocalEmitterState = NewStatelessEmitter->GetEmitterState();
				if (!NiagaraSystem.GetSystemStateData().bIgnoreSystemState)
				{
					Transferred = NiagaraLightweightConversion::MapEmitterStateFromSystem(NiagaraSystem, LocalEmitterState);
					UE_LOGF(LogNiagaraLightweightConversion, Log, "ConvertToLightweight: Transferred %d lifecycle field(s) from SYSTEM state.", Transferred);
				}
				else
				{
					Transferred = NiagaraLightweightConversion::MapEmitterStateFromModule(MakeReader(FuncNode->GetFunctionName()), *FuncNode, LocalEmitterState);
					UE_LOGF(LogNiagaraLightweightConversion, Log, "ConvertToLightweight: Transferred %d lifecycle field(s) from emitter SELF state.", Transferred);
				}
				NewStatelessEmitter->SetEmitterState(LocalEmitterState);
				continue;
			}
			// Spawn modules (SpawnBurst_Instantaneous / SpawnRate) -> stateless SpawnInfo array.
			if (ScriptName.Contains(TEXT("Spawn")))
			{
				FNiagaraStatelessSpawnInfo* SpawnInfo = (SpawnInfoIndex < NewStatelessEmitter->GetNumSpawnInfos())
					? NewStatelessEmitter->GetSpawnInfoByIndex(SpawnInfoIndex)
					: &NewStatelessEmitter->AddSpawnInfo();
				if (SpawnInfo != nullptr)
				{
					const int32 SpawnFields = NiagaraLightweightConversion::MapSpawnInfo(MakeReader(FuncNode->GetFunctionName()), *FuncNode, ScriptName, *SpawnInfo);
					ModulesValuesTransferred += SpawnFields;
					++SpawnInfoIndex;
					UE_LOGF(LogNiagaraLightweightConversion, Log, "ConvertToLightweight: Mapped spawn module '%ls' -> SpawnInfo (%d field(s))", *ScriptName, SpawnFields);
				}
				continue;
			}

			const TCHAR* MatchedModuleClass = nullptr;
			for (const FModuleMapping& Candidate : ModuleMappings)
			{
				if (ScriptName.Contains(Candidate.SourceScriptToken))
				{
					MatchedModuleClass = Candidate.ModuleClassName;
					break;
				}
			}

			if (MatchedModuleClass != nullptr)
			{
				SourceNodeByModuleClass.Add(MatchedModuleClass, FuncNode);
			}
			else
			{
				++ModulesSkipped;
				Warnings.Add(FString::Printf(TEXT("Module '%s' has no lightweight equivalent and was skipped."), *ScriptName));
			}
		}

		// Enable each matching module (exact class-name match) and transfer its values from RapidIterationParameters.
		for (UNiagaraStatelessModule* Module : NewStatelessEmitter->GetModules())
		{
			if (Module == nullptr)
			{
				continue;
			}
			UNiagaraNodeFunctionCall** SourceNodePtr = SourceNodeByModuleClass.Find(Module->GetClass()->GetName());
			if (SourceNodePtr == nullptr || *SourceNodePtr == nullptr)
			{
				continue;
			}
			UNiagaraNodeFunctionCall& SourceNode = **SourceNodePtr;

			Module->SetIsModuleEnabled(true);
			++ModulesConverted;

			const NiagaraLightweightConversion::FRapidIterationReader Reader = MakeReader(SourceNode.GetFunctionName());

			// Modules without a mapper (or unsupported value modes) are enabled with defaults and warned.
			using namespace NiagaraLightweightConversion;
			int32 Transferred = 0;
			if (UNiagaraStatelessModule_InitializeParticle* InitModule = Cast<UNiagaraStatelessModule_InitializeParticle>(Module))
			{
				Transferred = MapInitializeParticle(Reader, SourceNode, *InitModule, Warnings);
			}
			else if (UNiagaraStatelessModule_GravityForce* GravityModule = Cast<UNiagaraStatelessModule_GravityForce>(Module))
			{
				Transferred = MapGravityForce(Reader, SourceNode, *GravityModule);
			}
			else if (UNiagaraStatelessModule_Drag* DragModule = Cast<UNiagaraStatelessModule_Drag>(Module))
			{
				Transferred = MapDrag(Reader, *DragModule);
			}
			else if (UNiagaraStatelessModule_CameraOffset* CameraOffsetModule = Cast<UNiagaraStatelessModule_CameraOffset>(Module))
			{
				Transferred = MapCameraOffset(Reader, SourceNode, *CameraOffsetModule);
			}
			else if (UNiagaraStatelessModule_AccelerationForce* AccelModule = Cast<UNiagaraStatelessModule_AccelerationForce>(Module))
			{
				Transferred = MapAccelerationForce(Reader, SourceNode, *AccelModule);
			}
			else if (UNiagaraStatelessModule_AddVelocity* AddVelocityModule = Cast<UNiagaraStatelessModule_AddVelocity>(Module))
			{
				Transferred = MapAddVelocity(Reader, SourceNode, *AddVelocityModule, Warnings);
			}
			else if (UNiagaraStatelessModule_DynamicMaterialParameters* DynMatModule = Cast<UNiagaraStatelessModule_DynamicMaterialParameters>(Module))
			{
				Transferred = MapDynamicMaterialParameters(Reader, SourceNode, *DynMatModule);
			}
			else if (UNiagaraStatelessModule_ScaleColor* ScaleColorModule = Cast<UNiagaraStatelessModule_ScaleColor>(Module))
			{
				Transferred = MapScaleColor(Reader, SourceNode, *ScaleColorModule);
			}
			else if (UNiagaraStatelessModule_ScaleMeshSize* ScaleMeshSizeModule = Cast<UNiagaraStatelessModule_ScaleMeshSize>(Module))
			{
				Transferred = MapScaleMeshSize(SourceNode, *ScaleMeshSizeModule);
			}
			else if (UNiagaraStatelessModule_LightAttributes* LightModule = Cast<UNiagaraStatelessModule_LightAttributes>(Module))
			{
				Transferred = MapLightAttributes(Reader, *LightModule);
			}
			else if (UNiagaraStatelessModule_ShapeLocation* ShapeModule = Cast<UNiagaraStatelessModule_ShapeLocation>(Module))
			{
				Transferred = MapShapeLocation(Reader, SourceNode, *ShapeModule, Warnings);
			}

			ModulesValuesTransferred += Transferred;
			if (Transferred == 0)
			{
				Warnings.Add(FString::Printf(TEXT("Module '%s' enabled with default settings (values not transferred)."), *Module->GetClass()->GetName()));
			}

			UE_LOGF(LogNiagaraLightweightConversion, Log, "ConvertToLightweight: Enabled module %ls (%d value field(s))", *Module->GetClass()->GetName(), Transferred);
		}
	}
	else
	{
		Warnings.Add(TEXT("Could not access emitter graph source for module translation."));
	}

	// PostEditChange so the details panel refreshes and runtime data rebuilds.
	NewStatelessEmitter->PostEditChange();

	// Phase 3: position the new overview node beside the original.
	SystemViewModel.GetEditorData().SynchronizeOverviewGraphWithSystem(NiagaraSystem);

	if (UEdGraph* OverviewGraph = SystemViewModel.GetEditorData().GetSystemOverviewGraph())
	{
		TArray<UNiagaraOverviewNode*> OverviewNodes;
		OverviewGraph->GetNodesOfClass<UNiagaraOverviewNode>(OverviewNodes);

		UNiagaraOverviewNode* SourceNode = nullptr;
		UNiagaraOverviewNode* NewNode = nullptr;
		for (UNiagaraOverviewNode* Node : OverviewNodes)
		{
			if (Node->GetEmitterHandleGuid() == EmitterHandleId)
			{
				SourceNode = Node;
			}
			else if (Node->GetEmitterHandleGuid() == NewHandleId)
			{
				NewNode = Node;
			}
		}

		if (SourceNode != nullptr && NewNode != nullptr)
		{
			NewNode->NodePosX = SourceNode->NodePosX + 250;
			NewNode->NodePosY = SourceNode->NodePosY;
		}
	}

	SystemViewModel.RefreshAll();
	// Request a (non-forced) recompile of the system so the new lightweight emitter builds.
	SystemViewModel.GetSystem().RequestCompile(false);

	// Phase 4: report.
	for (const FString& Warning : Warnings)
	{
		UE_LOGF(LogNiagaraLightweightConversion, Warning, "ConvertToLightweight: %ls", *Warning);
	}

	FString ToastMessage = FString::Printf(
		TEXT("Created lightweight emitter '%s'\n%d renderer(s), %d module(s) converted, %d skipped."),
		*NewEmitterName.ToString(), RenderersConverted, ModulesConverted, ModulesSkipped);
	if (Warnings.Num() > 0)
	{
		ToastMessage += FString::Printf(TEXT("\n%d warning(s) - see Output Log."), Warnings.Num());
	}

	FNotificationInfo SuccessNotification(FText::FromString(ToastMessage));
	SuccessNotification.ExpireDuration = 5.0f;
	SuccessNotification.bFireAndForget = true;
	SuccessNotification.bUseSuccessFailIcons = true;
	FSlateNotificationManager::Get().AddNotification(SuccessNotification)->SetCompletionState(SNotificationItem::CS_Success);

	UE_LOGF(LogNiagaraLightweightConversion, Log,
		"ConvertToLightweight: Created '%ls' from '%ls' (%d renderers, %d modules converted, %d value field(s) transferred, %d skipped, %d warnings)",
		*NewEmitterName.ToString(), *SourceName.ToString(), RenderersConverted, ModulesConverted, ModulesValuesTransferred, ModulesSkipped, Warnings.Num());
}

#undef LOCTEXT_NAMESPACE
