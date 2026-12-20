// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "AssetOperations/NiagaraStackAssetOperations.h"

#include "AssetOperations/NiagaraDataInterfaceAssetOperations.h"
#include "AssetOperations/NiagaraStackAssetOperationsInternal.h"
#include "Containers/Map.h"
#include "EdGraph/EdGraphPin.h"
#include "EdGraphSchema_Niagara.h"
#include "INiagaraEditorTypeUtilities.h"
#include "NiagaraCommon.h"
#include "NiagaraConstants.h"
#include "NiagaraDataInterface.h"
#include "NiagaraEditorModule.h"
#include "NiagaraEditorUtilities.h"
#include "NiagaraEmitter.h"
#include "NiagaraEmitterHandle.h"
#include "NiagaraGraph.h"
#include "NiagaraNodeAssignment.h"
#include "NiagaraNodeCustomHlsl.h"
#include "NiagaraNodeFunctionCall.h"
#include "NiagaraNodeInput.h"
#include "NiagaraNodeOutput.h"
#include "NiagaraNodeParameterMapGet.h"
#include "NiagaraNodeParameterMapSet.h"
#include "NiagaraParameterDefinitions.h"
#include "NiagaraParameterMapHistory.h"
#include "NiagaraScratchPadContainer.h"
#include "NiagaraScript.h"
#include "NiagaraScriptMergeManager.h"
#include "NiagaraScriptSource.h"
#include "NiagaraScriptVariable.h"
#include "NiagaraSimulationStageBase.h"
#include "NiagaraSystem.h"
#include "NiagaraSystemEditorData.h"
#include "NiagaraTrace.h"
#include "NiagaraVariableMetaData.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "ScopedTransaction.h"
#include "StructUtils/InstancedStruct.h"
#include "StructUtils/SharedStruct.h"
#include "StructUtils/StructView.h"
#include "Templates/SharedPointer.h"
#include "UObject/ObjectKey.h"
#include "ViewModels/Stack/NiagaraParameterHandle.h"
#include "ViewModels/Stack/NiagaraStackGraphUtilities.h"

namespace NiagaraStackAssetOperations
{
	// Shared so a broadcast keeps its delegate while listeners subscribe for other systems.
	TMap<TObjectKey<UNiagaraSystem>, TSharedRef<UE::Niagara::AssetOperations::FOnInputValueChanged>>& GetSystemInputValueListeners()
	{
		static TMap<TObjectKey<UNiagaraSystem>, TSharedRef<UE::Niagara::AssetOperations::FOnInputValueChanged>> Listeners;
		return Listeners;
	}
}

#define LOCTEXT_NAMESPACE "NiagaraModuleAssetOperations"

namespace UE::Niagara::AssetOperations
{

FOnModuleEnabledChanged& OnModuleEnabledChanged()
{
	static FOnModuleEnabledChanged Delegate;
	return Delegate;
}

FOnModuleRemoved& OnModuleRemoved()
{
	static FOnModuleRemoved Delegate;
	return Delegate;
}

FOnModuleAdded& OnModuleAdded()
{
	static FOnModuleAdded Delegate;
	return Delegate;
}

FOnModuleMoved& OnModuleMoved()
{
	static FOnModuleMoved Delegate;
	return Delegate;
}

FOnSetParametersEntryAdded& OnSetParametersEntryAdded()
{
	static FOnSetParametersEntryAdded Delegate;
	return Delegate;
}

FOnParameterUsersRemoved& OnParameterUsersRemoved()
{
	static FOnParameterUsersRemoved Delegate;
	return Delegate;
}

FOnDataInterfacesRemoved& OnDataInterfacesRemoved()
{
	static FOnDataInterfacesRemoved Delegate;
	return Delegate;
}

FOnInputValueChanged& OnInputValueChanged()
{
	static FOnInputValueChanged Delegate;
	return Delegate;
}

FOnInputValueChanged& OnInputValueChanged(const UNiagaraSystem& System)
{
	check(IsInGameThread());
	TMap<TObjectKey<UNiagaraSystem>, TSharedRef<FOnInputValueChanged>>& Listeners = NiagaraStackAssetOperations::GetSystemInputValueListeners();
	if (const TSharedRef<FOnInputValueChanged>* Found = Listeners.Find(&System))
	{
		return Found->Get();
	}
	return Listeners.Add(&System, MakeShared<FOnInputValueChanged>()).Get();
}

void RemoveInputValueListener(const UNiagaraSystem& System, const UObject& Listener)
{
	TMap<TObjectKey<UNiagaraSystem>, TSharedRef<FOnInputValueChanged>>& Listeners = NiagaraStackAssetOperations::GetSystemInputValueListeners();
	if (const TSharedRef<FOnInputValueChanged>* Found = Listeners.Find(&System))
	{
		(*Found)->RemoveAll(&Listener);
		if (!(*Found)->IsBound())
		{
			Listeners.Remove(&System);
		}
	}
}

namespace StackAssetOperationsPrivate
{
	/** Whether a call added to Graph can take NodeId, which no node of the graph may have already. */
	bool CanUseNodeId(const UNiagaraGraph* Graph, const FGuid& NodeId, FText& OutReason)
	{
		if (NodeId.IsValid() && Graph != nullptr && Graph->Nodes.ContainsByPredicate([&NodeId](const UEdGraphNode* Node) { return Node != nullptr && Node->NodeGuid == NodeId; }))
		{
			OutReason = FText::Format(LOCTEXT("NodeIdTaken", "The node id {0} is already used in the stack's graph."), FText::FromString(NodeId.ToString(EGuidFormats::DigitsWithHyphens)));
			return false;
		}
		return true;
	}

	/** Whether a call can be named CallName: its inputs' pins are namespaced by it, which a '.' would split. Empty derives the name from the script's. */
	bool CanUseCallName(const FString& CallName, FText& OutReason)
	{
		constexpr int32 MaxCallNameLength = NAME_SIZE / 2;
		if (CallName.Contains(TEXT(".")) || CallName.Len() > MaxCallNameLength)
		{
			OutReason = FText::Format(LOCTEXT("CallNameInvalid", "'{0}' cannot name a call: a call's name has no '.' and at most {1} characters."), FText::FromString(CallName.Left(64)), MaxCallNameLength);
			return false;
		}
		return true;
	}

	/** Whether an input of InputType can take a value of FromType; the graph connects a position and a vector whatever the strict type setting, which validation warns about. */
	bool CanInputTakeType(const FNiagaraTypeDefinition& FromType, const FNiagaraTypeDefinition& InputType)
	{
		const FNiagaraTypeDefinition& Position = FNiagaraTypeDefinition::GetPositionDef();
		const FNiagaraTypeDefinition& Vector = FNiagaraTypeDefinition::GetVec3Def();
		return FNiagaraEditorUtilities::AreTypesAssignable(FromType, InputType) || (FromType == Position && InputType == Vector) || (FromType == Vector && InputType == Position);
	}

	/** Names a call just added and gives it its id, before its inputs are set up, as the stack keys them by both. */
	void ApplyCallIdentity(UNiagaraNodeFunctionCall& ModuleNode, const FString& CallName, const FGuid& NodeId)
	{
		if (!CallName.IsEmpty() && ModuleNode.GetFunctionName() != CallName)
		{
			ModuleNode.Modify();
			ModuleNode.SuggestName(CallName, true);
		}
		if (NodeId.IsValid())
		{
			ModuleNode.Modify();
			ModuleNode.NodeGuid = NodeId;
			// The graph's cached traversal finds a call's inputs by node id, so it must be rebuilt for the new one.
			ModuleNode.MarkNodeRequiresSynchronization(TEXT("AssetOperations set the node id"), true);
		}
	}

	UNiagaraGraph* GetEmitterGraph(const FNiagaraEmitterHandle& Handle)
	{
		const FVersionedNiagaraEmitterData* EmitterData = Handle.GetEmitterData();
		const UNiagaraScriptSource* Source = EmitterData != nullptr ? Cast<UNiagaraScriptSource>(EmitterData->GraphSource) : nullptr;
		return Source != nullptr ? Source->NodeGraph : nullptr;
	}

	// Parameters a user created, or a binding names, leave empty reference collections behind, so only real references count.
	bool IsReferencedByGraph(const UNiagaraGraph* Graph, const FNiagaraVariable& Parameter)
	{
		const FNiagaraGraphParameterReferenceCollection* References = Graph != nullptr ? Graph->GetParameterReferenceMap().Find(Parameter) : nullptr;
		return References != nullptr && References->ParameterReferences.Num() > 0;
	}

	/** The parameters RemoveUnreferencedParameterUsers would clear, with stack context ones in the namespace they run in. */
	TArray<FNiagaraVariable> FindUnreferencedParameters(const UNiagaraSystem& System, FGuid EmitterHandleId, TConstArrayView<FNiagaraVariable> Parameters, TOptional<FName> StackContextNamespace)
	{
		const FNiagaraEmitterHandle* OwningHandle = EmitterHandleId.IsValid() ? System.GetEmitterHandles().FindByPredicate([&EmitterHandleId](const FNiagaraEmitterHandle& Handle) { return Handle.GetId() == EmitterHandleId; }) : nullptr;
		TArray<const UNiagaraGraph*> AllGraphs;
		if (const UNiagaraScriptSource* SystemSource = System.GetSystemSpawnScript() != nullptr ? Cast<UNiagaraScriptSource>(System.GetSystemSpawnScript()->GetLatestSource()) : nullptr)
		{
			AllGraphs.Add(SystemSource->NodeGraph);
		}
		for (const FNiagaraEmitterHandle& Handle : System.GetEmitterHandles())
		{
			if (const UNiagaraGraph* Graph = GetEmitterGraph(Handle))
			{
				AllGraphs.Add(Graph);
			}
		}

		TArray<FNiagaraVariable> Unreferenced;
		for (const FNiagaraVariable& Authored : Parameters)
		{
			FNiagaraVariable Parameter = Authored;
			if (StackContextNamespace.IsSet())
			{
				Parameter.ReplaceRootNamespace(FNiagaraConstants::StackContextNamespaceString, StackContextNamespace->ToString());
			}
			if (Parameter.IsInNameSpace(FNiagaraConstants::EmitterNamespaceString) || Parameter.IsInNameSpace(FNiagaraConstants::ParticleAttributeNamespaceString))
			{
				const UNiagaraGraph* Graph = OwningHandle != nullptr ? GetEmitterGraph(*OwningHandle) : nullptr;
				if (Graph != nullptr && !IsReferencedByGraph(Graph, Parameter) && !IsReferencedByGraph(Graph, Authored))
				{
					Unreferenced.AddUnique(Parameter);
				}
			}
			else if (Parameter.IsInNameSpace(FNiagaraConstants::UserNamespaceString) || Parameter.IsInNameSpace(FNiagaraConstants::SystemNamespaceString))
			{
				if (!AllGraphs.ContainsByPredicate([&Parameter](const UNiagaraGraph* Graph) { return IsReferencedByGraph(Graph, Parameter); }))
				{
					Unreferenced.AddUnique(Parameter);
				}
			}
		}
		return Unreferenced;
	}

	/** Clears Unreferenced, as FindUnreferencedParameters returns them; running instances are left for the caller to reset. */
	void RemoveParameterUsers(UNiagaraSystem& System, const FNiagaraEmitterHandle& EmitterHandle, const TArray<FNiagaraVariable>& Unreferenced)
	{
		if (Unreferenced.IsEmpty())
		{
			return;
		}
		const FGuid EmitterHandleId = EmitterHandle.GetId();
		const FNiagaraEmitterHandle* OwningHandle = EmitterHandleId.IsValid() ? System.GetEmitterHandles().FindByPredicate([&EmitterHandleId](const FNiagaraEmitterHandle& Handle) { return Handle.GetId() == EmitterHandleId; }) : nullptr;
		for (const FNiagaraVariable& Parameter : Unreferenced)
		{
			if (Parameter.IsInNameSpace(FNiagaraConstants::UserNamespaceString) || Parameter.IsInNameSpace(FNiagaraConstants::SystemNamespaceString))
			{
				// HandleVariableRemoved removes an exposed User parameter without recording the system for undo.
				System.Modify();
				System.HandleVariableRemoved(Parameter, false);
			}
			else if (OwningHandle != nullptr)
			{
				const FVersionedNiagaraEmitter Emitter = OwningHandle->GetInstance();
				Emitter.Emitter->HandleVariableRemoved(Parameter, false, Emitter.Version);
			}
		}
		OnParameterUsersRemoved().Broadcast(System, EmitterHandle, Unreferenced);
	}

	/** Whether the stack exists, is well formed and has a place for a module at Index. */
	bool CanStackTakeModuleAt(UNiagaraSystem& System, const FNiagaraEmitterHandle& EmitterHandle, ENiagaraScriptUsage Usage, FGuid UsageId, int32 Index, FText& OutReason)
	{
		const FText UsageName = StaticEnum<ENiagaraScriptUsage>()->GetDisplayNameTextByValue(static_cast<int64>(Usage));
		const FGuid EmitterHandleId = EmitterHandle.GetId();
		const FNiagaraEmitterHandle* Handle = EmitterHandleId.IsValid() ? System.GetEmitterHandles().FindByPredicate([&EmitterHandleId](const FNiagaraEmitterHandle& Candidate) { return Candidate.GetId() == EmitterHandleId; }) : nullptr;
		if (Handle != nullptr && Handle->GetEmitterMode() == ENiagaraEmitterMode::Stateless)
		{
			OutReason = FText::Format(LOCTEXT("LightweightEmitter", "Emitter '{0}' is lightweight; lightweight emitters have no module stacks."), FText::FromName(Handle->GetName()));
			return false;
		}
		UNiagaraNodeOutput* OutputNode = FindStackOutputNode(System, EmitterHandle, Usage, UsageId);
		if (OutputNode == nullptr)
		{
			OutReason = FText::Format(LOCTEXT("NoStack", "'{0}' has no {1} stack for emitter handle {2} and usage id {3}."), FText::FromString(System.GetPathName()), UsageName, FText::FromString(EmitterHandleId.ToString(EGuidFormats::DigitsWithHyphens)), FText::FromString(UsageId.ToString(EGuidFormats::DigitsWithHyphens)));
			return false;
		}
		// A stack graph is at least its input and output groups, which inserting a module asserts on.
		TArray<FNiagaraStackGraphUtilities::FStackNodeGroup> StackNodeGroups;
		FNiagaraStackGraphUtilities::GetStackNodeGroups(*OutputNode, StackNodeGroups);
		if (StackNodeGroups.Num() < 2)
		{
			OutReason = FText::Format(LOCTEXT("MalformedStack", "The {0} stack's graph is malformed, so it cannot take a module; open it in the system editor to repair it."), UsageName);
			return false;
		}
		TArray<UNiagaraNodeFunctionCall*> Modules;
		FNiagaraStackGraphUtilities::GetOrderedModuleNodes(*OutputNode, Modules);
		if (Index < INDEX_NONE || Index > Modules.Num())
		{
			OutReason = FText::Format(LOCTEXT("IndexOutsideStack", "Index {0} is outside the stack, which has {1} modules; use 0 to {1}, or -1 to append."), FText::AsNumber(Index), FText::AsNumber(Modules.Num()));
			return false;
		}
		return true;
	}

	/**
	 * The targets a Set Parameters module is made with and the pin default it holds for each value. A data interface has no pin default; it is
	 * applied to the placed module by ApplySetParametersDataInterfaces.
	 */
	bool ResolveSetParametersEntries(TConstArrayView<FSetParametersEntry> Entries, TArray<FNiagaraVariable>& OutTargets, TArray<FString>& OutDefaults, FText& OutReason)
	{
		const UEdGraphSchema_Niagara* Schema = GetDefault<UEdGraphSchema_Niagara>();
		TSet<FName> Names;
		for (const FSetParametersEntry& Entry : Entries)
		{
			const FName Name = Entry.Target.GetName();
			const FNiagaraTypeDefinition& Type = Entry.Target.GetType();
			const FText NameText = FText::FromName(Name);
			const FString NameString = Name.ToString();
			if (Name.IsNone() || !NameString.Contains(TEXT(".")) || NameString.StartsWith(TEXT(".")) || NameString.EndsWith(TEXT(".")) || NameString.Contains(TEXT("..")))
			{
				OutReason = FText::Format(LOCTEXT("SetParametersTargetName", "'{0}' is not a parameter a module can write; name it with its namespace, as in Particles.Color."), NameText);
				return false;
			}
			if (!Type.IsValid() || Type == FNiagaraTypeDefinition::GetGenericNumericDef() || Type == FNiagaraTypeDefinition::GetParameterMapDef())
			{
				OutReason = FText::Format(LOCTEXT("SetParametersTargetType", "'{0}' needs a concrete type to be written."), NameText);
				return false;
			}
			bool bIsDuplicate = false;
			Names.Add(Name, &bIsDuplicate);
			if (bIsDuplicate)
			{
				OutReason = FText::Format(LOCTEXT("SetParametersDuplicateTarget", "'{0}' is written more than once; a Set Parameters module writes each parameter once."), NameText);
				return false;
			}

			OutTargets.Emplace(Type, Name);
			FString& Default = OutDefaults.AddDefaulted_GetRef();
			if (Entry.DefaultText.IsSet())
			{
				const TSharedPtr<INiagaraEditorTypeUtilities, ESPMode::ThreadSafe> TypeUtilities = FNiagaraEditorModule::Get().GetTypeUtilities(Type.RemoveStaticDef());
				FNiagaraVariable Parsed(Type.RemoveStaticDef(), Name);
				const FString& Text = *Entry.DefaultText;
				const bool bParses = Text.IsEmpty() || (TypeUtilities.IsValid() && TypeUtilities->CanHandlePinDefaults() && TypeUtilities->SetValueFromPinDefaultString(Text, Parsed));
				if (Entry.Value.IsValid() || !bParses)
				{
					OutReason = FText::Format(LOCTEXT("SetParametersDefaultText", "'{0}' is given the default text '{1}', which is not a {2} pin default or comes with a value as well; give either one."), NameText, FText::FromString(Text.Left(64)), Type.GetNameText());
					return false;
				}
				Default = Text;
				continue;
			}
			if (!Entry.Value.IsValid())
			{
				Default = FNiagaraConstants::GetAttributeDefaultValue(Entry.Target);
				continue;
			}
			if (Entry.Value.GetMode() == ENiagaraVariantMode::Object)
			{
				OutReason = FText::Format(LOCTEXT("SetParametersObjectValue", "'{0}' is given an object value, which a Set Parameters module cannot be added with yet; leave its value unset and set it on the module."), NameText);
				return false;
			}
			if (!Entry.Value.IsValidLiteral(Type.RemoveStaticDef()))
			{
				OutReason = FText::Format(LOCTEXT("SetParametersValueType", "The value for '{0}' is not a {1}, the parameter's type."), NameText, Type.GetNameText());
				return false;
			}
			// The pin default of an enum falls back to its first value for one the enum does not declare; a bitflags enum holds any mask.
			const UEnum* Enum = Type.GetEnum();
			if (Enum != nullptr && !Enum->HasAnyEnumFlags(EEnumFlags::Flags) && !Enum->HasMetaData(TEXT("Bitflags")) && !Enum->IsValidEnumValue(Entry.Value.GetBytesValue<int32>(Type.RemoveStaticDef())))
			{
				OutReason = FText::Format(LOCTEXT("SetParametersEnumValue", "The value for '{0}' is not one {1} declares."), NameText, Type.GetNameText());
				return false;
			}
			if (Type.IsDataInterface() || Schema->TryGetPinDefaultValueFromNiagaraVariant(Entry.Target, Entry.Value, Default))
			{
				continue;
			}
			// A type with no pin default form takes its default from an empty pin, so only that value can be held.
			FNiagaraVariable TypeDefault(Type, Name);
			FNiagaraEditorUtilities::ResetVariableToDefaultValue(TypeDefault);
			if (!TypeDefault.IsDataAllocated() || TypeDefault.GetSizeInBytes() != Entry.Value.GetNumBytes() || FMemory::Memcmp(TypeDefault.GetData(), Entry.Value.GetBytes(), Entry.Value.GetNumBytes()) != 0)
			{
				OutReason = FText::Format(LOCTEXT("SetParametersValueUnsupported", "A Set Parameters module cannot be added holding a {1} value other than its default, which '{0}' is given; leave its value unset and set it on the module."), NameText, Type.GetNameText());
				return false;
			}
		}
		return true;
	}

	/** Copies each data interface value into the module's input for its target, which a pin default cannot carry. */
	void ApplySetParametersDataInterfaces(UNiagaraNodeAssignment& Module, TConstArrayView<FSetParametersEntry> Entries)
	{
		for (const FSetParametersEntry& Entry : Entries)
		{
			const UNiagaraDataInterface* Source = Entry.Value.GetMode() == ENiagaraVariantMode::DataInterface ? Entry.Value.GetDataInterface() : nullptr;
			if (Source == nullptr)
			{
				continue;
			}
			// The module's input for a target is the target in its Module namespace, such as Module.Emitter.Grid.
			const FNiagaraParameterHandle InputHandle = FNiagaraParameterHandle::CreateAliasedModuleParameterHandle(FNiagaraParameterHandle::CreateModuleParameterHandle(Entry.Target.GetName()), &Module);
			UEdGraphPin& OverridePin = FNiagaraStackGraphUtilities::GetOrCreateStackFunctionInputOverridePin(Module, InputHandle, Entry.Target.GetType(), FGuid(), FGuid());
			// Applying the input defaults may already have given the input a default data interface.
			const UNiagaraNodeInput* ExistingInput = OverridePin.LinkedTo.Num() == 1 ? Cast<UNiagaraNodeInput>(OverridePin.LinkedTo[0]->GetOwningNode()) : nullptr;
			UNiagaraDataInterface* Target = ExistingInput != nullptr ? ExistingInput->GetDataInterface() : nullptr;
			if (Target != nullptr && Target->GetClass() == Source->GetClass())
			{
				Target->Modify();
			}
			else
			{
				FNiagaraStackGraphUtilities::RemoveNodesForStackFunctionInputOverridePin(OverridePin);
				Target = nullptr;
				FNiagaraStackGraphUtilities::SetDataInterfaceValueForFunctionInput(OverridePin, Source->GetClass(), InputHandle.GetParameterHandleString().ToString(), Target);
			}
			if (Target != nullptr)
			{
				Source->CopyTo(Target);
			}
		}
	}

	/** The system's emitter handle the node-based code takes: the invalid one for the system's own stacks. */
	const FNiagaraEmitterHandle& GetEmitterHandle(const UNiagaraSystem& System, const FNiagaraStackHandle& Stack)
	{
		const FNiagaraEmitterHandle* Handle = Private::FindEmitterHandle(System, Stack);
		return Handle != nullptr ? *Handle : FNiagaraEmitterHandle::InvalidHandle;
	}

	FGuid GetUsageId(const FNiagaraStackHandle& Stack)
	{
		return Stack.GetUsageId().Get(FGuid());
	}

	/** Whether the handle names a stack the system can have: one of its own, or one of an emitter it holds. */
	bool IsStackOf(const UNiagaraSystem& System, const FNiagaraStackHandle& Stack)
	{
		return Stack.IsValid() && (Stack.IsSystemStack() || Private::FindEmitterHandle(System, Stack) != nullptr);
	}

	bool IsStackOf(const UNiagaraSystem& System, const FNiagaraStackHandle& Stack, FText& OutReason)
	{
		if (!Stack.IsValid())
		{
			OutReason = LOCTEXT("StackHandleInvalid", "The stack handle is not valid, so it names no stack to add a module to.");
			return false;
		}

		if (!IsStackOf(System, Stack))
		{
			OutReason = FText::Format(LOCTEXT("StackEmitterMissing", "'{0}' does not have the emitter the stack handle names."), FText::FromString(System.GetPathName()));
			return false;
		}

		return true;
	}

	/** Null for a stack the system does not have. */
	UNiagaraNodeOutput* FindStackOutputNode(UNiagaraSystem& System, const FNiagaraStackHandle& Stack)
	{
		return IsStackOf(System, Stack) ? AssetOperations::FindStackOutputNode(System, GetEmitterHandle(System, Stack), Stack.GetUsage(), GetUsageId(Stack)) : nullptr;
	}

	/** A module passes the parameter map on to the next one; a dynamic input returns a value to the input it supplies. */
	bool IsModule(UNiagaraNodeFunctionCall& FunctionCall)
	{
		return FNiagaraStackGraphUtilities::GetParameterMapOutputPin(FunctionCall) != nullptr;
	}

	/** A scratch pad of another system or emitter would be called from a stack whose owner does not own it. */
	bool IsScratchPadOf(const UNiagaraScript& Script, const UNiagaraSystem& System, const FVersionedNiagaraEmitterData* EmitterData)
	{
		const bool bIsSystemScratchPad = Script.GetOuter() == &System && System.ScratchPadScripts.Contains(&Script);
		const bool bIsEmitterScratchPad = EmitterData != nullptr && EmitterData->ScratchPads != nullptr && EmitterData->ScratchPads->Scripts.Contains(&Script);
		// An emitter without a parent owns the scratch pads its former parent left in ParentScratchPads, as the merge counts them.
		const bool bIsFormerParentScratchPad = EmitterData != nullptr && EmitterData->GetParent().Emitter == nullptr && EmitterData->ParentScratchPads != nullptr && EmitterData->ParentScratchPads->Scripts.Contains(&Script);
		return bIsSystemScratchPad || bIsEmitterScratchPad || bIsFormerParentScratchPad;
	}

	/** Whether Script has Version, an invalid one standing for the exposed version, and if not, why. */
	bool HasScriptVersion(const UNiagaraScript& Script, const FGuid& Version, FText& OutReason)
	{
		if (!Version.IsValid() || (Script.IsVersioningEnabled() && Script.GetScriptData(Version) != nullptr))
		{
			return true;
		}

		if (!Script.IsVersioningEnabled())
		{
			OutReason = FText::Format(LOCTEXT("NotVersioned", "'{0}' is not versioned, so it takes no version; leave the version empty."), FText::FromString(Script.GetName()));
			return false;
		}

		const FString Versions = FString::JoinBy(Script.GetAllAvailableVersions(), TEXT(", "), [](const FNiagaraAssetVersion& Available)
		{
			return FString::Printf(TEXT("%d.%d"), Available.MajorVersion, Available.MinorVersion);
		});

		OutReason = FText::Format(LOCTEXT("UnknownVersion", "'{0}' has no version {1}; it has {2}. Leave the version empty for the exposed one."), FText::FromString(Script.GetName()), FText::FromString(Version.ToString(EGuidFormats::DigitsWithHyphens)), FText::FromString(Versions));
		return false;
	}

	/** Null for a call the system does not have and for a node that is not a module, which only a handle assembled from a wrong node names. */
	UNiagaraNodeFunctionCall* ResolveModule(UNiagaraSystem& System, const FNiagaraModuleHandle& Module)
	{
		UNiagaraNodeFunctionCall* FunctionCall = Private::FindScriptCall(System, Module);
		return FunctionCall != nullptr && IsModule(*FunctionCall) ? FunctionCall : nullptr;
	}

	/** The Set Parameters module a handle identifies in the system, or null with OutReason, when given, saying why it identifies none. */
	UNiagaraNodeAssignment* FindSetParametersModule(UNiagaraSystem& System, const FNiagaraModuleHandle& Module, FText* OutReason)
	{
		UNiagaraNodeFunctionCall* FunctionCall = StackAssetOperationsPrivate::ResolveModule(System, Module);
		if (FunctionCall == nullptr)
		{
			if (OutReason != nullptr)
			{
				*OutReason = FText::Format(LOCTEXT("SetParametersModuleMissing", "'{0}' does not have the module the handle names; it may have been removed or moved to another stack."), FText::FromString(System.GetPathName()));
			}

			return nullptr;
		}

		UNiagaraNodeAssignment* Assignment = Cast<UNiagaraNodeAssignment>(FunctionCall);
		if (Assignment == nullptr && OutReason != nullptr)
		{
			*OutReason = FText::Format(LOCTEXT("NotSetParametersModule", "'{0}' is not a Set Parameters module."), FText::FromString(FunctionCall->GetFunctionName()));
		}

		return Assignment;
	}

	/** An emitter edited as an asset has no owning system; its view updates the system it previews. */
	void CompleteObjectInputChange(UNiagaraSystem* OwningSystem, UNiagaraNodeFunctionCall& FunctionCall, const FNiagaraVariableBase& Input)
	{
		if (OwningSystem != nullptr)
		{
			UE::Niagara::AssetOperations::PropagateObjectInputChange(*OwningSystem, FunctionCall, Input);
			FNiagaraSystemUpdateContext UpdateContext(OwningSystem, true);
		}
	}

	/** Whether the call is a module, not a dynamic input, in an emitter stack the parent emitter's merges into. */
	bool IsInheritedModule(UNiagaraNodeFunctionCall& FunctionCall, const FVersionedNiagaraEmitter& Emitter, UNiagaraNodeOutput* Output)
	{
		const FVersionedNiagaraEmitterData* EmitterData = Emitter.Emitter != nullptr ? Emitter.GetEmitterData() : nullptr;
		if (EmitterData == nullptr || Output == nullptr || EmitterData->GetParent().Emitter == nullptr || !FNiagaraScriptMergeManager::Get()->IsMergeableScriptUsage(Output->GetUsage()))
		{
			return false;
		}
		TArray<UNiagaraNodeFunctionCall*> Modules;
		FNiagaraStackGraphUtilities::GetOrderedModuleNodes(*Output, Modules);
		return Modules.Contains(&FunctionCall);
	}
}

namespace Private
{
	bool RemoveModule(UNiagaraSystem& OwningSystem, const FNiagaraEmitterHandle& OwningEmitterHandle, UNiagaraNodeFunctionCall& ModuleNode, bool bShouldTransact);
	bool CanAddModule(UNiagaraSystem& System, const FNiagaraEmitterHandle& EmitterHandle, ENiagaraScriptUsage Usage, FGuid UsageId, const UNiagaraScript& ModuleScript, int32 Index, FText& OutReason, const FGuid& Version, const FGuid& NodeId, const FString& CallName);
	FNiagaraModuleHandle AddModule(UNiagaraSystem& System, const FNiagaraEmitterHandle& EmitterHandle, ENiagaraScriptUsage Usage, FGuid UsageId, UNiagaraScript& ModuleScript, int32 Index, const FAddModuleOptions& Options, bool bShouldTransact);
	bool CanAddSetParametersModule(UNiagaraSystem& System, const FNiagaraEmitterHandle& EmitterHandle, ENiagaraScriptUsage Usage, FGuid UsageId, TConstArrayView<FSetParametersEntry> Entries, int32 Index, FText& OutReason, const FGuid& NodeId, const FString& CallName);
	FNiagaraModuleHandle AddSetParametersModule(UNiagaraSystem& System, const FNiagaraEmitterHandle& EmitterHandle, ENiagaraScriptUsage Usage, FGuid UsageId, TConstArrayView<FSetParametersEntry> Entries, int32 Index, const FAddSetParametersModuleOptions& Options, bool bShouldTransact);
	bool CanAddSetParametersEntry(UNiagaraSystem& System, const UNiagaraNodeAssignment& Module, const FSetParametersEntry& Entry, FText& OutReason);
	bool AddSetParametersEntry(UNiagaraSystem& System, UNiagaraNodeAssignment& Module, const FSetParametersEntry& Entry, const FAddSetParametersEntryOptions& Options, bool bShouldTransact);
	bool CanRemoveSetParametersEntry(UNiagaraSystem& System, const UNiagaraNodeAssignment& Module, const FNiagaraVariableBase& Target, FText& OutReason);
	bool RemoveSetParametersEntry(UNiagaraSystem& System, UNiagaraNodeAssignment& Module, const FNiagaraVariableBase& Target, bool bShouldTransact, bool* OutClearedUsers);
}

FNiagaraStackHandle Private::MakeStackHandle(const FNiagaraEmitterHandle& EmitterHandle, ENiagaraScriptUsage Usage, const FGuid& UsageId)
{
	const bool bIsSystemUsage = Usage == ENiagaraScriptUsage::SystemSpawnScript || Usage == ENiagaraScriptUsage::SystemUpdateScript;
	const bool bHasUsageId = Usage == ENiagaraScriptUsage::ParticleEventScript || Usage == ENiagaraScriptUsage::ParticleSimulationStageScript;
	// The factories refuse a missing emitter or id; what they cannot see is one given where the usage takes none.
	if ((bIsSystemUsage && EmitterHandle.GetId().IsValid()) || (!bHasUsageId && UsageId.IsValid()))
	{
		return FNiagaraStackHandle();
	}

	switch (Usage)
	{
	case ENiagaraScriptUsage::SystemSpawnScript:
		return FNiagaraStackHandle::SystemSpawn();
	case ENiagaraScriptUsage::SystemUpdateScript:
		return FNiagaraStackHandle::SystemUpdate();
	case ENiagaraScriptUsage::EmitterSpawnScript:
		return FNiagaraStackHandle::EmitterSpawn(EmitterHandle);
	case ENiagaraScriptUsage::EmitterUpdateScript:
		return FNiagaraStackHandle::EmitterUpdate(EmitterHandle);
	case ENiagaraScriptUsage::ParticleSpawnScript:
	case ENiagaraScriptUsage::ParticleSpawnScriptInterpolated:
		return FNiagaraStackHandle::ParticleSpawn(EmitterHandle);
	case ENiagaraScriptUsage::ParticleUpdateScript:
		return FNiagaraStackHandle::ParticleUpdate(EmitterHandle);
	case ENiagaraScriptUsage::ParticleEventScript:
		return FNiagaraStackHandle::EventHandler(EmitterHandle, UsageId);
	case ENiagaraScriptUsage::ParticleSimulationStageScript:
		return FNiagaraStackHandle::SimulationStage(EmitterHandle, UsageId);
	default:
		return FNiagaraStackHandle();
	}
}

const FNiagaraEmitterHandle* Private::FindEmitterHandle(const UNiagaraSystem& System, const FNiagaraStackHandle& Stack)
{
	const FGuid& EmitterId = FHandleAccess::GetEmitterId(Stack);
	return EmitterId.IsValid() ? System.GetEmitterHandles().FindByPredicate([&EmitterId](const FNiagaraEmitterHandle& Handle) { return Handle.GetId() == EmitterId; }) : nullptr;
}

FNiagaraScriptCallHandle Private::MakeScriptCallHandle(const UNiagaraSystem& System, UNiagaraNodeFunctionCall& FunctionCall)
{
	// A call whose script is missing is still placed, and can be disabled or removed.
	const UNiagaraNodeOutput* OutputNode = FNiagaraStackGraphUtilities::GetEmitterOutputNodeForStackNode(FunctionCall);
	FNiagaraEmitterHandle EmitterHandle;
	if (OutputNode == nullptr || !FindStackEmitterHandle(System, FunctionCall, EmitterHandle))
	{
		return FNiagaraScriptCallHandle();
	}

	const FNiagaraStackHandle Stack = MakeStackHandle(EmitterHandle, OutputNode->GetUsage(), OutputNode->GetUsageId());
	return Stack.IsValid() ? FHandleAccess::MakeScriptCall(Stack, FunctionCall.NodeGuid) : FNiagaraScriptCallHandle();
}

FNiagaraModuleHandle Private::MakeModuleHandle(const UNiagaraSystem& System, UNiagaraNodeFunctionCall& FunctionCall)
{
	const FNiagaraScriptCallHandle ScriptCall = StackAssetOperationsPrivate::IsModule(FunctionCall) ? MakeScriptCallHandle(System, FunctionCall) : FNiagaraScriptCallHandle();
	return ScriptCall.IsValid() ? FHandleAccess::MakeModule(ScriptCall.GetStack(), FunctionCall.NodeGuid) : FNiagaraModuleHandle();
}

FNiagaraDynamicInputHandle Private::MakeDynamicInputHandle(const UNiagaraSystem& System, UNiagaraNodeFunctionCall& FunctionCall)
{
	const FNiagaraScriptCallHandle ScriptCall = !StackAssetOperationsPrivate::IsModule(FunctionCall) ? MakeScriptCallHandle(System, FunctionCall) : FNiagaraScriptCallHandle();
	return ScriptCall.IsValid() ? FHandleAccess::MakeDynamicInput(ScriptCall.GetStack(), FunctionCall.NodeGuid) : FNiagaraDynamicInputHandle();
}

UNiagaraNodeFunctionCall* Private::FindScriptCall(UNiagaraSystem& System, const FNiagaraScriptCallHandle& ScriptCall)
{
	const UNiagaraNodeOutput* OutputNode = ScriptCall.IsValid() ? StackAssetOperationsPrivate::FindStackOutputNode(System, ScriptCall.GetStack()) : nullptr;
	const UNiagaraGraph* Graph = OutputNode != nullptr ? OutputNode->GetNiagaraGraph() : nullptr;
	if (Graph == nullptr)
	{
		return nullptr;
	}

	const FGuid& NodeId = FHandleAccess::GetNodeId(ScriptCall);
	for (UEdGraphNode* Node : Graph->Nodes)
	{
		UNiagaraNodeFunctionCall* FunctionCall = Node != nullptr && Node->NodeGuid == NodeId ? Cast<UNiagaraNodeFunctionCall>(Node) : nullptr;
		// A custom expression is a function call node, but it calls no script.
		if (FunctionCall != nullptr && FunctionCall->IsA<UNiagaraNodeCustomHlsl>())
		{
			return nullptr;
		}

		// The stacks of an emitter share one graph, so finding the id in it does not put the call in this stack.
		if (FunctionCall != nullptr && FNiagaraStackGraphUtilities::GetEmitterOutputNodeForStackNode(*FunctionCall) == OutputNode)
		{
			return FunctionCall;
		}
	}

	return nullptr;
}

UNiagaraNodeFunctionCall* Private::FindScriptCallToRead(const UNiagaraSystem& System, const FNiagaraScriptCallHandle& ScriptCall)
{
	return FindScriptCall(const_cast<UNiagaraSystem&>(System), ScriptCall);
}

TOptional<ENiagaraScriptCallKind> GetScriptCallKind(const UNiagaraSystem& System, const FNiagaraScriptCallHandle& ScriptCall)
{
	UNiagaraNodeFunctionCall* FunctionCall = Private::FindScriptCallToRead(System, ScriptCall);
	if (FunctionCall == nullptr)
	{
		return TOptional<ENiagaraScriptCallKind>();
	}

	return StackAssetOperationsPrivate::IsModule(*FunctionCall) ? ENiagaraScriptCallKind::Module : ENiagaraScriptCallKind::DynamicInput;
}

FNiagaraModuleHandle AsModule(const UNiagaraSystem& System, const FNiagaraScriptCallHandle& ScriptCall)
{
	UNiagaraNodeFunctionCall* FunctionCall = Private::FindScriptCallToRead(System, ScriptCall);
	return FunctionCall != nullptr ? Private::MakeModuleHandle(System, *FunctionCall) : FNiagaraModuleHandle();
}

FNiagaraDynamicInputHandle AsDynamicInput(const UNiagaraSystem& System, const FNiagaraScriptCallHandle& ScriptCall)
{
	UNiagaraNodeFunctionCall* FunctionCall = Private::FindScriptCallToRead(System, ScriptCall);
	return FunctionCall != nullptr ? Private::MakeDynamicInputHandle(System, *FunctionCall) : FNiagaraDynamicInputHandle();
}

TArray<FNiagaraStackHandle> GetSystemStacks(const UNiagaraSystem& System)
{
	TArray<FNiagaraStackHandle> Stacks;
	if (System.GetSystemSpawnScript() != nullptr)
	{
		Stacks.Add(FNiagaraStackHandle::SystemSpawn());
	}

	if (System.GetSystemUpdateScript() != nullptr)
	{
		Stacks.Add(FNiagaraStackHandle::SystemUpdate());
	}

	return Stacks;
}

TArray<FNiagaraStackHandle> GetEmitterStacks(const UNiagaraSystem& System, const FNiagaraEmitterHandle& EmitterHandle)
{
	TArray<FNiagaraStackHandle> Stacks;
	const FGuid EmitterHandleId = EmitterHandle.GetId();
	const FNiagaraEmitterHandle* Handle = EmitterHandleId.IsValid() ? System.GetEmitterHandles().FindByPredicate([&EmitterHandleId](const FNiagaraEmitterHandle& Candidate) { return Candidate.GetId() == EmitterHandleId; }) : nullptr;
	const FVersionedNiagaraEmitterData* EmitterData = Handle != nullptr && Handle->GetEmitterMode() != ENiagaraEmitterMode::Stateless ? Handle->GetEmitterData() : nullptr;
	if (Handle == nullptr || EmitterData == nullptr)
	{
		return Stacks;
	}

	Stacks.Add(FNiagaraStackHandle::EmitterSpawn(*Handle));
	Stacks.Add(FNiagaraStackHandle::EmitterUpdate(*Handle));
	Stacks.Add(FNiagaraStackHandle::ParticleSpawn(*Handle));
	Stacks.Add(FNiagaraStackHandle::ParticleUpdate(*Handle));
	for (const FNiagaraEventScriptProperties& EventHandler : EmitterData->GetEventHandlers())
	{
		if (EventHandler.Script != nullptr && EventHandler.Script->GetUsageId().IsValid())
		{
			Stacks.Add(FNiagaraStackHandle::EventHandler(*Handle, EventHandler.Script->GetUsageId()));
		}
	}

	for (const UNiagaraSimulationStageBase* SimulationStage : EmitterData->GetSimulationStages())
	{
		if (SimulationStage != nullptr && SimulationStage->Script != nullptr && SimulationStage->Script->GetUsageId().IsValid())
		{
			Stacks.Add(FNiagaraStackHandle::SimulationStage(*Handle, SimulationStage->Script->GetUsageId()));
		}
	}

	return Stacks;
}

TArray<FNiagaraModuleHandle> GetModules(UNiagaraSystem& System, const FNiagaraStackHandle& Stack)
{
	TArray<FNiagaraModuleHandle> Modules;
	UNiagaraNodeOutput* OutputNode = StackAssetOperationsPrivate::FindStackOutputNode(System, Stack);
	if (OutputNode == nullptr)
	{
		return Modules;
	}

	TArray<UNiagaraNodeFunctionCall*> ModuleNodes;
	FNiagaraStackGraphUtilities::GetOrderedModuleNodes(*OutputNode, ModuleNodes);
	for (const UNiagaraNodeFunctionCall* ModuleNode : ModuleNodes)
	{
		if (ModuleNode != nullptr)
		{
			Modules.Add(Private::FHandleAccess::MakeModule(Stack, ModuleNode->NodeGuid));
		}
	}

	return Modules;
}

bool CanMoveAndDeleteModule(UNiagaraSystem& System, const FNiagaraModuleHandle& Module, FVersionedNiagaraEmitter BaseEmitter)
{
	const UNiagaraNodeFunctionCall* ModuleNode = StackAssetOperationsPrivate::ResolveModule(System, Module);
	const UNiagaraNodeOutput* OutputNode = ModuleNode != nullptr ? StackAssetOperationsPrivate::FindStackOutputNode(System, Module.GetStack()) : nullptr;
	if (OutputNode == nullptr)
	{
		return false;
	}

	if (BaseEmitter.Emitter == nullptr)
	{
		return true;
	}

	TSharedRef<FNiagaraScriptMergeManager> MergeManager = FNiagaraScriptMergeManager::Get();
	return !MergeManager->IsMergeableScriptUsage(OutputNode->GetUsage()) || !MergeManager->HasBaseModule(BaseEmitter, OutputNode->GetUsage(), OutputNode->GetUsageId(), ModuleNode->NodeGuid);
}

void SetModuleEnabled(UNiagaraSystem& System, const FNiagaraModuleHandle& Module, bool bEnabled, bool bShouldTransact)
{
	if (UNiagaraNodeFunctionCall* ModuleNode = StackAssetOperationsPrivate::ResolveModule(System, Module))
	{
		const FScopedTransaction Transaction(LOCTEXT("EnableDisableModule", "Enable/Disable Module"), bShouldTransact);
		FNiagaraStackGraphUtilities::SetModuleIsEnabled(*ModuleNode, bEnabled);
		OnModuleEnabledChanged().Broadcast(System, Module);
	}
}

bool RemoveModule(UNiagaraSystem& System, const FNiagaraModuleHandle& Module, bool bShouldTransact)
{
	UNiagaraNodeFunctionCall* ModuleNode = StackAssetOperationsPrivate::ResolveModule(System, Module);
	if (ModuleNode == nullptr)
	{
		return false;
	}

	const FNiagaraEmitterHandle& EmitterHandle = StackAssetOperationsPrivate::GetEmitterHandle(System, Module.GetStack());
	return Private::RemoveModule(System, EmitterHandle, *ModuleNode, bShouldTransact);
}

bool Private::RemoveModule(UNiagaraSystem& OwningSystem, const FNiagaraEmitterHandle& OwningEmitterHandle, UNiagaraNodeFunctionCall& ModuleNode, bool bShouldTransact)
{
	const FScopedTransaction Transaction(LOCTEXT("RemoveModule", "Delete modules"), bShouldTransact);
	// Once removed the call is in no stack, so its handle has to be made first.
	const FNiagaraModuleHandle Module = MakeModuleHandle(OwningSystem, ModuleNode);
	// Read while the module is still in its stack, whose output node gives the namespace its stack context targets run in.
	const UNiagaraNodeAssignment* Assignment = Cast<UNiagaraNodeAssignment>(&ModuleNode);
	const TArray<FNiagaraVariable> AssignmentTargets = Assignment != nullptr ? Assignment->GetAssignmentTargets() : TArray<FNiagaraVariable>();
	const TOptional<FName> StackContextNamespace = Assignment != nullptr ? FNiagaraStackGraphUtilities::GetNamespaceForOutputNode(FNiagaraStackGraphUtilities::GetEmitterOutputNodeForStackNode(ModuleNode)) : TOptional<FName>();
	TArray<TWeakObjectPtr<UNiagaraNodeInput>> RemovedNodes;
	if (FNiagaraStackGraphUtilities::RemoveModuleFromStack(OwningSystem, OwningEmitterHandle.GetId(), ModuleNode, RemovedNodes) == false)
	{
		return false;
	}

	UNiagaraGraph* Graph = ModuleNode.GetNiagaraGraph();
	Graph->NotifyGraphNeedsRecompile();
	FNiagaraStackGraphUtilities::RelayoutGraph(*ModuleNode.GetGraph());
	TArray<UNiagaraDataInterface*> RemovedDataInterfaces;
	for (TWeakObjectPtr<UNiagaraNodeInput> InputNode : RemovedNodes)
	{
		if (InputNode != nullptr && InputNode->Usage == ENiagaraInputNodeUsage::Parameter && InputNode->GetDataInterface() != nullptr)
		{
			RemovedDataInterfaces.Add(InputNode->GetDataInterface());
		}
	}
	StackAssetOperationsPrivate::RemoveParameterUsers(OwningSystem, OwningEmitterHandle, StackAssetOperationsPrivate::FindUnreferencedParameters(OwningSystem, OwningEmitterHandle.GetId(), AssignmentTargets, StackContextNamespace));
	PropagateDataObjectChange(OwningSystem, RemovedDataInterfaces);
	OnModuleRemoved().Broadcast(OwningSystem, Module, TArray<UObject*>(RemovedDataInterfaces));
	FNiagaraSystemUpdateContext UpdateContext(&OwningSystem, true);
	return true;
}

bool MoveModule(UNiagaraSystem& System, const FNiagaraModuleHandle& Module, int32 Index, bool bShouldTransact)
{
	UNiagaraNodeFunctionCall* ModuleNode = StackAssetOperationsPrivate::ResolveModule(System, Module);
	UNiagaraNodeOutput* OutputNode = ModuleNode != nullptr ? StackAssetOperationsPrivate::FindStackOutputNode(System, Module.GetStack()) : nullptr;
	if (OutputNode == nullptr)
	{
		return false;
	}

	TArray<UNiagaraNodeFunctionCall*> ModuleNodes;
	FNiagaraStackGraphUtilities::GetOrderedModuleNodes(*OutputNode, ModuleNodes);
	const int32 SourceIndex = ModuleNodes.IndexOfByKey(ModuleNode);
	const int32 TargetIndex = Index == INDEX_NONE ? ModuleNodes.Num() - 1 : Index;
	if (SourceIndex == INDEX_NONE || !ModuleNodes.IsValidIndex(TargetIndex))
	{
		return false;
	}

	if (TargetIndex == SourceIndex)
	{
		return true;
	}

	const FNiagaraEmitterHandle& EmitterHandle = StackAssetOperationsPrivate::GetEmitterHandle(System, Module.GetStack());
	UNiagaraScript* StackScript = FNiagaraEditorUtilities::GetScriptFromSystem(System, EmitterHandle.GetId(), OutputNode->GetUsage(), OutputNode->GetUsageId());
	if (StackScript == nullptr)
	{
		return false;
	}

	const FScopedTransaction Transaction(LOCTEXT("MoveModule", "Move module"), bShouldTransact);
	// The utility inserts before a module of the stack as it is before the move, which still holds the moved module.
	const int32 InsertIndex = TargetIndex < SourceIndex ? TargetIndex : TargetIndex + 1;
	UNiagaraNodeFunctionCall* MovedNode = nullptr;
	FNiagaraStackGraphUtilities::MoveModule(*StackScript, *ModuleNode, System, EmitterHandle.GetId(), OutputNode->GetUsage(), OutputNode->GetUsageId(), InsertIndex, false, MovedNode);
	if (MovedNode == nullptr)
	{
		return false;
	}

	UNiagaraGraph* Graph = OutputNode->GetNiagaraGraph();
	FNiagaraStackGraphUtilities::RelayoutGraph(*Graph);
	Graph->NotifyGraphNeedsRecompile();
	OnModuleMoved().Broadcast(System, Module);
	return true;
}

bool RemoveUnreferencedParameterUsers(UNiagaraSystem& System, const FNiagaraEmitterHandle& EmitterHandle, TConstArrayView<FNiagaraVariable> Parameters, TOptional<FName> StackContextNamespace, bool bShouldTransact)
{
	const TArray<FNiagaraVariable> Unreferenced = StackAssetOperationsPrivate::FindUnreferencedParameters(System, EmitterHandle.GetId(), Parameters, StackContextNamespace);
	if (Unreferenced.IsEmpty())
	{
		return false;
	}
	const FScopedTransaction Transaction(LOCTEXT("RemoveUnreferencedParameterUsers", "Remove parameter users"), bShouldTransact);
	StackAssetOperationsPrivate::RemoveParameterUsers(System, EmitterHandle, Unreferenced);
	FNiagaraSystemUpdateContext UpdateContext(&System, true);
	return true;
}

UNiagaraNodeOutput* FindStackOutputNode(UNiagaraSystem& System, const FNiagaraEmitterHandle& EmitterHandle, ENiagaraScriptUsage Usage, FGuid UsageId)
{
	const FGuid EmitterHandleId = EmitterHandle.GetId();
	if (EmitterHandleId.IsValid())
	{
		const FNiagaraEmitterHandle* Handle = System.GetEmitterHandles().FindByPredicate([&EmitterHandleId](const FNiagaraEmitterHandle& Candidate) { return Candidate.GetId() == EmitterHandleId; });
		if (Handle == nullptr || Handle->GetEmitterMode() == ENiagaraEmitterMode::Stateless || Handle->GetEmitterData() == nullptr)
		{
			return nullptr;
		}
	}
	UNiagaraScript* StackScript = FNiagaraEditorUtilities::GetScriptFromSystem(System, EmitterHandleId, Usage, UsageId);
	return StackScript != nullptr ? FNiagaraEditorUtilities::GetScriptOutputNode(*StackScript) : nullptr;
}

bool FindStackEmitterHandle(const UNiagaraSystem& System, const UNiagaraNode& Node, FNiagaraEmitterHandle& OutEmitterHandle)
{
	const UNiagaraGraph* Graph = Node.GetNiagaraGraph();
	const UNiagaraScriptSource* SystemSource = System.GetSystemSpawnScript() != nullptr ? Cast<UNiagaraScriptSource>(System.GetSystemSpawnScript()->GetLatestSource()) : nullptr;
	if (SystemSource != nullptr && SystemSource->NodeGraph == Graph)
	{
		OutEmitterHandle = FNiagaraEmitterHandle();
		return true;
	}
	for (const FNiagaraEmitterHandle& Handle : System.GetEmitterHandles())
	{
		const FVersionedNiagaraEmitterData* EmitterData = Handle.GetEmitterData();
		const UNiagaraScriptSource* EmitterSource = EmitterData != nullptr ? Cast<UNiagaraScriptSource>(EmitterData->GraphSource) : nullptr;
		if (EmitterSource != nullptr && EmitterSource->NodeGraph == Graph)
		{
			OutEmitterHandle = Handle;
			return true;
		}
	}
	return false;
}

bool CanAddModule(UNiagaraSystem& System, const FNiagaraStackHandle& Stack, const UNiagaraScript& ModuleScript, int32 Index, FText& OutReason, const FGuid& Version, const FGuid& NodeId, const FString& CallName)
{
	return StackAssetOperationsPrivate::IsStackOf(System, Stack, OutReason) && Private::CanAddModule(System, StackAssetOperationsPrivate::GetEmitterHandle(System, Stack), Stack.GetUsage(), StackAssetOperationsPrivate::GetUsageId(Stack), ModuleScript, Index, OutReason, Version, NodeId, CallName);
}

FNiagaraModuleHandle AddModule(UNiagaraSystem& System, const FNiagaraStackHandle& Stack, UNiagaraScript& ModuleScript, int32 Index, const FAddModuleOptions& Options, bool bShouldTransact)
{
	if (!StackAssetOperationsPrivate::IsStackOf(System, Stack))
	{
		return FNiagaraModuleHandle();
	}

	return Private::AddModule(System, StackAssetOperationsPrivate::GetEmitterHandle(System, Stack), Stack.GetUsage(), StackAssetOperationsPrivate::GetUsageId(Stack), ModuleScript, Index, Options, bShouldTransact);
}

bool CanAddSetParametersModule(UNiagaraSystem& System, const FNiagaraStackHandle& Stack, TConstArrayView<FSetParametersEntry> Entries, int32 Index, FText& OutReason, const FGuid& NodeId, const FString& CallName)
{
	return StackAssetOperationsPrivate::IsStackOf(System, Stack, OutReason) && Private::CanAddSetParametersModule(System, StackAssetOperationsPrivate::GetEmitterHandle(System, Stack), Stack.GetUsage(), StackAssetOperationsPrivate::GetUsageId(Stack), Entries, Index, OutReason, NodeId, CallName);
}

FNiagaraModuleHandle AddSetParametersModule(UNiagaraSystem& System, const FNiagaraStackHandle& Stack, TConstArrayView<FSetParametersEntry> Entries, int32 Index, const FAddSetParametersModuleOptions& Options, bool bShouldTransact)
{
	if (!StackAssetOperationsPrivate::IsStackOf(System, Stack))
	{
		return FNiagaraModuleHandle();
	}

	return Private::AddSetParametersModule(System, StackAssetOperationsPrivate::GetEmitterHandle(System, Stack), Stack.GetUsage(), StackAssetOperationsPrivate::GetUsageId(Stack), Entries, Index, Options, bShouldTransact);
}

bool Private::CanAddModule(UNiagaraSystem& System, const FNiagaraEmitterHandle& EmitterHandle, ENiagaraScriptUsage Usage, FGuid UsageId, const UNiagaraScript& ModuleScript, int32 Index, FText& OutReason, const FGuid& Version, const FGuid& NodeId, const FString& CallName)
{
	const FText UsageName = StaticEnum<ENiagaraScriptUsage>()->GetDisplayNameTextByValue(static_cast<int64>(Usage));
	const FGuid EmitterHandleId = EmitterHandle.GetId();
	if (ModuleScript.GetUsage() != ENiagaraScriptUsage::Module)
	{
		OutReason = FText::Format(LOCTEXT("NotModuleScript", "'{0}' is not a module script."), FText::FromString(ModuleScript.GetPathName()));
		return false;
	}
	const FNiagaraEmitterHandle* Handle = EmitterHandleId.IsValid() ? System.GetEmitterHandles().FindByPredicate([&EmitterHandleId](const FNiagaraEmitterHandle& Candidate) { return Candidate.GetId() == EmitterHandleId; }) : nullptr;
	const FVersionedNiagaraEmitterData* EmitterData = Handle != nullptr && Handle->GetEmitterMode() == ENiagaraEmitterMode::Standard ? Handle->GetEmitterData() : nullptr;
	if (!ModuleScript.IsAsset() && !StackAssetOperationsPrivate::IsScratchPadOf(ModuleScript, System, EmitterData))
	{
		OutReason = FText::Format(LOCTEXT("ModuleNotOwned", "'{0}' is neither a module asset nor one of the scratch pads of '{1}' or of the target emitter; make it a scratch pad of this system, or a module asset to share it between systems."), FText::FromString(ModuleScript.GetPathName()), FText::FromString(System.GetPathName()));
		return false;
	}
	if (!StackAssetOperationsPrivate::HasScriptVersion(ModuleScript, Version, OutReason))
	{
		return false;
	}
	const FVersionedNiagaraScriptData* ModuleData = ModuleScript.GetScriptData(Version.IsValid() ? Version : ModuleScript.GetExposedVersion().VersionGuid);
	const int32 ModuleUsageBitmask = ModuleData != nullptr ? ModuleData->ModuleUsageBitmask : 0;
	if (!UNiagaraScript::IsSupportedUsageContextForBitmask(ModuleUsageBitmask, Usage))
	{
		const FString Supported = FString::JoinBy(UNiagaraScript::GetSupportedUsageContextsForBitmask(ModuleUsageBitmask, true), TEXT(", "), [](ENiagaraScriptUsage SupportedUsage) { return StaticEnum<ENiagaraScriptUsage>()->GetDisplayNameTextByValue(static_cast<int64>(SupportedUsage)).ToString(); });
		OutReason = FText::Format(LOCTEXT("UnsupportedStack", "'{0}' cannot be added to the {1} stack; it supports {2}."), FText::FromString(ModuleScript.GetName()), UsageName, Supported.IsEmpty() ? LOCTEXT("NoStacks", "no stacks") : FText::FromString(Supported));
		return false;
	}
	if (!StackAssetOperationsPrivate::CanStackTakeModuleAt(System, EmitterHandle, Usage, UsageId, Index, OutReason))
	{
		return false;
	}
	return StackAssetOperationsPrivate::CanUseNodeId(FindStackOutputNode(System, EmitterHandle, Usage, UsageId)->GetNiagaraGraph(), NodeId, OutReason) && StackAssetOperationsPrivate::CanUseCallName(CallName, OutReason);
}

FNiagaraModuleHandle Private::AddModule(UNiagaraSystem& System, const FNiagaraEmitterHandle& EmitterHandle, ENiagaraScriptUsage Usage, FGuid UsageId, UNiagaraScript& ModuleScript, int32 Index, const FAddModuleOptions& Options, bool bShouldTransact)
{
	FText Reason;
	if (!CanAddModule(System, EmitterHandle, Usage, UsageId, ModuleScript, Index, Reason, Options.Version, Options.NodeId, Options.CallName))
	{
		return FNiagaraModuleHandle();
	}
	UNiagaraNodeOutput* OutputNode = FindStackOutputNode(System, EmitterHandle, Usage, UsageId);

	const FScopedTransaction Transaction(LOCTEXT("AddModule", "Add module"), bShouldTransact);
	System.Modify();
	FNiagaraStackGraphUtilities::FAddScriptModuleToStackArgs Args(&ModuleScript, *OutputNode);
	Args.TargetIndex = Index;
	Args.bFixupTargetIndex = Options.bFixupIndexForDependencies;
	Args.VersionGuid = Options.Version;
	UNiagaraNodeFunctionCall* ModuleNode = FNiagaraStackGraphUtilities::AddScriptModuleToStack(Args);
	StackAssetOperationsPrivate::ApplyCallIdentity(*ModuleNode, Options.CallName, Options.NodeId);
	// An input the module's static switches cull is unused, so it is not initialized. Setting one must still work; it is a bug if it does not.
	const bool bIncludeInputsCulledBySwitch = false;
	Private::ApplyInputDefaults(*ModuleNode, bIncludeInputsCulledBySwitch);
	UNiagaraGraph* Graph = OutputNode->GetNiagaraGraph();
	FNiagaraStackGraphUtilities::RelayoutGraph(*Graph);
	Graph->NotifyGraphNeedsRecompile();
	if (Options.bRequestCompile)
	{
		System.RequestCompile(false);
	}
	const FNiagaraModuleHandle Module = Private::MakeModuleHandle(System, *ModuleNode);
	OnModuleAdded().Broadcast(System, Module);
	return Module;
}

bool Private::CanAddSetParametersModule(UNiagaraSystem& System, const FNiagaraEmitterHandle& EmitterHandle, ENiagaraScriptUsage Usage, FGuid UsageId, TConstArrayView<FSetParametersEntry> Entries, int32 Index, FText& OutReason, const FGuid& NodeId, const FString& CallName)
{
	TArray<FNiagaraVariable> Targets;
	TArray<FString> Defaults;
	return StackAssetOperationsPrivate::CanStackTakeModuleAt(System, EmitterHandle, Usage, UsageId, Index, OutReason)
		&& StackAssetOperationsPrivate::CanUseNodeId(FindStackOutputNode(System, EmitterHandle, Usage, UsageId)->GetNiagaraGraph(), NodeId, OutReason)
		&& StackAssetOperationsPrivate::CanUseCallName(CallName, OutReason)
		&& StackAssetOperationsPrivate::ResolveSetParametersEntries(Entries, Targets, Defaults, OutReason);
}

FNiagaraModuleHandle Private::AddSetParametersModule(UNiagaraSystem& System, const FNiagaraEmitterHandle& EmitterHandle, ENiagaraScriptUsage Usage, FGuid UsageId, TConstArrayView<FSetParametersEntry> Entries, int32 Index, const FAddSetParametersModuleOptions& Options, bool bShouldTransact)
{
	FText Reason;
	TArray<FNiagaraVariable> Targets;
	TArray<FString> Defaults;
	if (!CanAddSetParametersModule(System, EmitterHandle, Usage, UsageId, Entries, Index, Reason, Options.NodeId, Options.CallName) || !StackAssetOperationsPrivate::ResolveSetParametersEntries(Entries, Targets, Defaults, Reason))
	{
		return FNiagaraModuleHandle();
	}
	UNiagaraNodeOutput* OutputNode = FindStackOutputNode(System, EmitterHandle, Usage, UsageId);

	const FScopedTransaction Transaction(LOCTEXT("AddSetParametersModule", "Add Set Parameters module"), bShouldTransact);
	System.Modify();
	UNiagaraNodeAssignment* ModuleNode = FNiagaraStackGraphUtilities::AddParameterModuleToStack(Targets, *OutputNode, Index, Defaults);
	StackAssetOperationsPrivate::ApplyCallIdentity(*ModuleNode, Options.CallName, Options.NodeId);
	const bool bIncludeInputsCulledBySwitch = false;
	// Before the data interface values, which a reset would otherwise replace.
	Private::ApplyInputDefaults(*ModuleNode, bIncludeInputsCulledBySwitch);
	StackAssetOperationsPrivate::ApplySetParametersDataInterfaces(*ModuleNode, Entries);
	UNiagaraGraph* Graph = OutputNode->GetNiagaraGraph();
	FNiagaraStackGraphUtilities::RelayoutGraph(*Graph);
	Graph->NotifyGraphNeedsRecompile();
	if (Options.bRequestCompile)
	{
		System.RequestCompile(false);
	}
	const FNiagaraModuleHandle Module = Private::MakeModuleHandle(System, *ModuleNode);
	OnModuleAdded().Broadcast(System, Module);
	return Module;
}

bool CanAddSetParametersEntry(UNiagaraSystem& System, const FNiagaraModuleHandle& Module, const FSetParametersEntry& Entry, FText& OutReason)
{
	const UNiagaraNodeAssignment* Assignment = StackAssetOperationsPrivate::FindSetParametersModule(System, Module, &OutReason);
	return Assignment != nullptr && Private::CanAddSetParametersEntry(System, *Assignment, Entry, OutReason);
}

bool AddSetParametersEntry(UNiagaraSystem& System, const FNiagaraModuleHandle& Module, const FSetParametersEntry& Entry, const FAddSetParametersEntryOptions& Options, bool bShouldTransact)
{
	UNiagaraNodeAssignment* Assignment = StackAssetOperationsPrivate::FindSetParametersModule(System, Module, nullptr);
	return Assignment != nullptr && Private::AddSetParametersEntry(System, *Assignment, Entry, Options, bShouldTransact);
}

bool CanRemoveSetParametersEntry(UNiagaraSystem& System, const FNiagaraModuleHandle& Module, const FNiagaraVariableBase& Target, FText& OutReason)
{
	const UNiagaraNodeAssignment* Assignment = StackAssetOperationsPrivate::FindSetParametersModule(System, Module, &OutReason);
	return Assignment != nullptr && Private::CanRemoveSetParametersEntry(System, *Assignment, Target, OutReason);
}

bool RemoveSetParametersEntry(UNiagaraSystem& System, const FNiagaraModuleHandle& Module, const FNiagaraVariableBase& Target, bool bShouldTransact, bool* OutClearedUsers)
{
	if (OutClearedUsers != nullptr)
	{
		*OutClearedUsers = false;
	}

	UNiagaraNodeAssignment* Assignment = StackAssetOperationsPrivate::FindSetParametersModule(System, Module, nullptr);
	return Assignment != nullptr && Private::RemoveSetParametersEntry(System, *Assignment, Target, bShouldTransact, OutClearedUsers);
}

bool Private::CanAddSetParametersEntry(UNiagaraSystem& System, const UNiagaraNodeAssignment& Module, const FSetParametersEntry& Entry, FText& OutReason)
{
	FNiagaraEmitterHandle EmitterHandle;
	if (!FindStackEmitterHandle(System, Module, EmitterHandle))
	{
		OutReason = FText::Format(LOCTEXT("SetParametersModuleNotInStack", "'{0}' is not a module in a stack of '{1}'."), FText::FromString(Module.GetFunctionName()), FText::FromString(System.GetPathName()));
		return false;
	}
	if (Module.GetAssignmentTargets().ContainsByPredicate([&Entry](const FNiagaraVariable& Written) { return Written.GetName() == Entry.Target.GetName(); }))
	{
		OutReason = FText::Format(LOCTEXT("SetParametersEntryExists", "'{0}' already writes '{1}'; remove that entry first to write it again."), FText::FromString(Module.GetFunctionName()), FText::FromName(Entry.Target.GetName()));
		return false;
	}
	TArray<FNiagaraVariable> Targets;
	TArray<FString> Defaults;
	return StackAssetOperationsPrivate::ResolveSetParametersEntries(MakeArrayView(&Entry, 1), Targets, Defaults, OutReason);
}

bool Private::AddSetParametersEntry(UNiagaraSystem& System, UNiagaraNodeAssignment& Module, const FSetParametersEntry& Entry, const FAddSetParametersEntryOptions& Options, bool bShouldTransact)
{
	FText Reason;
	TArray<FNiagaraVariable> Targets;
	TArray<FString> Defaults;
	if (!CanAddSetParametersEntry(System, Module, Entry, Reason) || !StackAssetOperationsPrivate::ResolveSetParametersEntries(MakeArrayView(&Entry, 1), Targets, Defaults, Reason))
	{
		return false;
	}

	const FScopedTransaction Transaction(FText::Format(LOCTEXT("AddSetParametersEntry", "Add the parameter {0}."), FText::FromName(Targets[0].GetName())), bShouldTransact);
	System.Modify();
	Module.AddParameter(Targets[0], Defaults[0]);
	Private::ApplyInputDefault(Module, FNiagaraVariableBase(Targets[0].GetType(), FNiagaraParameterHandle::CreateModuleParameterHandle(Targets[0].GetName()).GetParameterHandleString()));
	StackAssetOperationsPrivate::ApplySetParametersDataInterfaces(Module, MakeArrayView(&Entry, 1));
	// An object or data interface entry places a node for its value.
	FNiagaraStackGraphUtilities::RelayoutGraph(*Module.GetGraph());
	Module.GetNiagaraGraph()->NotifyGraphNeedsRecompile();
	if (Options.bRequestCompile)
	{
		System.RequestCompile(false);
	}
	OnSetParametersEntryAdded().Broadcast(System, MakeModuleHandle(System, Module));
	return true;
}

bool Private::CanRemoveSetParametersEntry(UNiagaraSystem& System, const UNiagaraNodeAssignment& Module, const FNiagaraVariableBase& Target, FText& OutReason)
{
	FNiagaraEmitterHandle EmitterHandle;
	if (!FindStackEmitterHandle(System, Module, EmitterHandle))
	{
		OutReason = FText::Format(LOCTEXT("SetParametersModuleNotInStack", "'{0}' is not a module in a stack of '{1}'."), FText::FromString(Module.GetFunctionName()), FText::FromString(System.GetPathName()));
		return false;
	}
	const FNiagaraVariable* Written = Module.GetAssignmentTargets().FindByPredicate([&Target](const FNiagaraVariable& Candidate) { return Candidate.GetName() == Target.GetName(); });
	if (Written == nullptr)
	{
		const FString WrittenNames = FString::JoinBy(Module.GetAssignmentTargets(), TEXT(", "), [](const FNiagaraVariable& Candidate) { return Candidate.GetName().ToString(); });
		OutReason = FText::Format(LOCTEXT("SetParametersEntryMissing", "'{0}' does not write '{1}'; it writes {2}."), FText::FromString(Module.GetFunctionName()), FText::FromName(Target.GetName()), WrittenNames.IsEmpty() ? LOCTEXT("SetParametersNoEntries", "nothing") : FText::FromString(WrittenNames));
		return false;
	}
	if (Written->GetType() != Target.GetType())
	{
		OutReason = FText::Format(LOCTEXT("SetParametersEntryType", "'{0}' writes '{1}' as a {2}, not a {3}."), FText::FromString(Module.GetFunctionName()), FText::FromName(Target.GetName()), Written->GetType().GetNameText(), Target.GetType().GetNameText());
		return false;
	}
	return true;
}

bool Private::RemoveSetParametersEntry(UNiagaraSystem& System, UNiagaraNodeAssignment& Module, const FNiagaraVariableBase& Target, bool bShouldTransact, bool* OutClearedUsers)
{
	if (OutClearedUsers != nullptr)
	{
		*OutClearedUsers = false;
	}
	FText Reason;
	FNiagaraEmitterHandle EmitterHandle;
	if (!CanRemoveSetParametersEntry(System, Module, Target, Reason) || !FindStackEmitterHandle(System, Module, EmitterHandle))
	{
		return false;
	}

	const FNiagaraVariable Variable(Target.GetType(), Target.GetName());
	const FScopedTransaction Transaction(FText::Format(LOCTEXT("RemoveSetParametersEntry", "Remove the parameter {0}."), FText::FromName(Target.GetName())), bShouldTransact);
	// The removal can change the rapid iteration parameters of the scripts the module runs in.
	TArray<TWeakObjectPtr<UNiagaraScript>> AffectedScripts;
	FNiagaraStackGraphUtilities::FindAffectedScripts(&System, EmitterHandle.GetInstance(), Module, AffectedScripts);
	for (const TWeakObjectPtr<UNiagaraScript>& AffectedScript : AffectedScripts)
	{
		if (AffectedScript.IsValid())
		{
			AffectedScript->Modify();
		}
	}
	// The input's value is found through the input, so it goes first.
	const FNiagaraParameterHandle InputHandle = FNiagaraParameterHandle::CreateAliasedModuleParameterHandle(FNiagaraParameterHandle::CreateModuleParameterHandle(Target.GetName()), &Module);
	if (UEdGraphPin* OverridePin = FNiagaraStackGraphUtilities::GetStackFunctionInputOverridePin(Module, InputHandle))
	{
		FNiagaraStackGraphUtilities::RemoveNodesForStackFunctionInputOverridePin(*OverridePin);
		UNiagaraNodeParameterMapSet* OverrideNode = CastChecked<UNiagaraNodeParameterMapSet>(OverridePin->GetOwningNode());
		OverrideNode->Modify();
		OverrideNode->RemovePin(OverridePin);
	}
	const TOptional<FName> StackContextNamespace = FNiagaraStackGraphUtilities::GetNamespaceForOutputNode(FNiagaraStackGraphUtilities::GetEmitterOutputNodeForStackNode(Module));
	Module.Modify();
	Module.RemoveParameter(Variable);
	Module.GetNiagaraGraph()->NotifyGraphNeedsRecompile();

	const TArray<FNiagaraVariable> Unreferenced = StackAssetOperationsPrivate::FindUnreferencedParameters(System, EmitterHandle.GetId(), { Variable }, StackContextNamespace);
	StackAssetOperationsPrivate::RemoveParameterUsers(System, EmitterHandle, Unreferenced);
	if (OutClearedUsers != nullptr)
	{
		*OutClearedUsers = !Unreferenced.IsEmpty();
	}
	FNiagaraSystemUpdateContext UpdateContext(&System, true);
	return true;
}

namespace Private
{
	TOptional<FNiagaraVariableMetaData> GetInputMetaData(const UNiagaraNodeFunctionCall& FunctionCall, const FNiagaraVariableBase& Input);
	bool SetObjectInputValue(UNiagaraNodeFunctionCall& FunctionCall, const FNiagaraVariableBase& Input, UObject* Object, bool bShouldTransact, UNiagaraSystem* HandleSystem);
	bool ResetInputToBase(UNiagaraNodeFunctionCall& FunctionCall, const FNiagaraVariableBase& Input, bool bShouldTransact, UNiagaraSystem* HandleSystem);

	FNiagaraScriptCallInputHandle MakeInputHandle(const FNiagaraScriptCallHandle& ScriptCall, const FNiagaraVariableBase& Variable)
	{
		return FHandleAccess::MakeInput(ScriptCall, Variable);
	}

	void BroadcastInputValueChanged(UNiagaraSystem* HandleSystem, UNiagaraNodeFunctionCall& FunctionCall, const FNiagaraVariableBase& Input)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE_ON_CHANNEL(UE::Niagara::AssetOperations::OnInputValueChanged, NiagaraChannel);

		if (HandleSystem == nullptr)
		{
			return;
		}
		const TSharedRef<FOnInputValueChanged>* FoundSystemListeners = NiagaraStackAssetOperations::GetSystemInputValueListeners().Find(HandleSystem);
		const TSharedPtr<FOnInputValueChanged> ListenersForSystem = FoundSystemListeners != nullptr && (*FoundSystemListeners)->IsBound() ? TSharedPtr<FOnInputValueChanged>(*FoundSystemListeners) : nullptr;
		// Finding the call's handle walks the system, which a build into a system no view shows does for every input it sets.
		if (!OnInputValueChanged().IsBound() && !ListenersForSystem.IsValid())
		{
			return;
		}
		// The node does not lead to this system: an emitter edited as an asset sits in a system that only refers to it.
		const FNiagaraScriptCallHandle ScriptCall = MakeScriptCallHandle(*HandleSystem, FunctionCall);
		if (ScriptCall.IsValid())
		{
			const FNiagaraScriptCallInputHandle InputHandle = MakeInputHandle(ScriptCall, Input);
			OnInputValueChanged().Broadcast(*HandleSystem, InputHandle);
			if (ListenersForSystem.IsValid())
			{
				ListenersForSystem->Broadcast(*HandleSystem, InputHandle);
			}
		}
	}
}

namespace Private
{
	/** The system or emitter whose subscribed parameter definitions apply to the stack the call sits in. */
	const INiagaraParameterDefinitionsSubscriber* FindDefinitionsSubscriber(const UNiagaraNodeFunctionCall& FunctionCall)
	{
		const UNiagaraSystem* System = FunctionCall.GetTypedOuter<UNiagaraSystem>();
		const UNiagaraSystemEditorData* SystemEditorData = System != nullptr ? Cast<UNiagaraSystemEditorData>(System->GetEditorData()) : nullptr;
		if (System != nullptr && (SystemEditorData == nullptr || !SystemEditorData->GetOwningSystemIsPlaceholder()))
		{
			return System;
		}

		// An emitter asset is edited inside a placeholder system, and the emitter is what subscribes.
		const UNiagaraGraph* Graph = FunctionCall.GetNiagaraGraph();
		const UNiagaraEmitter* Emitter = Graph != nullptr ? Graph->GetOwningEmitter().Emitter.Get() : nullptr;
		return Emitter;
	}

	/** Whether the called script has Input, by name and type, as a module input, one a static switch currently culls included. */
	bool IsModuleInput(const UNiagaraNodeFunctionCall& FunctionCall, const FNiagaraVariableBase& Input, const FCompileConstantResolver& ConstantResolver)
	{
		TArray<FNiagaraVariable> ModuleInputs;
		FNiagaraStackGraphUtilities::GetStackFunctionInputs(FunctionCall, ModuleInputs, ConstantResolver, FNiagaraStackGraphUtilities::ENiagaraGetStackFunctionInputPinsOptions::ModuleInputsOnly);
		return ModuleInputs.ContainsByPredicate([&Input](const FNiagaraVariable& ModuleInput)
		{
			return ModuleInput.GetName() == Input.GetName() && ModuleInput.GetType() == Input.GetType();
		});
	}

	FText MakeInputTransactionText(const FText& Action, const UNiagaraNodeFunctionCall& FunctionCall, const FNiagaraVariableBase& Input)
	{
		TArray<FText> PathSegments;
		const FVersionedNiagaraEmitter Emitter = FunctionCall.GetNiagaraGraph()->GetOwningEmitter();
		if (Emitter.Emitter != nullptr)
		{
			UNiagaraSystem* System = FunctionCall.GetTypedOuter<UNiagaraSystem>();
			const FNiagaraEmitterHandle* EmitterHandle = System != nullptr ? FNiagaraEditorUtilities::GetEmitterHandleForEmitter(*System, Emitter) : nullptr;
			PathSegments.Add(EmitterHandle != nullptr ? FText::FromName(EmitterHandle->GetName()) : FText::FromString(Emitter.Emitter->GetUniqueEmitterName()));
		}
		else
		{
			PathSegments.Add(NSLOCTEXT("Niagara", "TransactionPathSystem", "System"));
		}

		PathSegments.Add(FunctionCall.GetNodeTitle(ENodeTitleType::ListView));
		PathSegments.Add(FText::FromName(FNiagaraParameterHandle(Input.GetName()).GetName()));
		return FText::Format(NSLOCTEXT("Niagara", "InputTransactionFormat", "{0}: {1}"), Action, FText::Join(NSLOCTEXT("Niagara", "TransactionPathSeparator", " / "), PathSegments));
	}

	/** The stack a function call sits in and, once an input is resolved, how that input is addressed in it. */
	struct FInputSite
	{
		/** Null for a call in a standalone emitter. */
		UNiagaraSystem* System = nullptr;

		/** Empty for a call in one of the system's own stacks. */
		FVersionedNiagaraEmitter Emitter;
		UNiagaraNodeOutput* Output = nullptr;
		UNiagaraGraph* CalledGraph = nullptr;
		FNiagaraParameterHandle AliasedHandle;
		bool bStatic = false;

		FCompileConstantResolver MakeConstantResolver() const
		{
			return Emitter.Emitter != nullptr ? FCompileConstantResolver(Emitter, Output->GetUsage()) : FCompileConstantResolver(System, Output->GetUsage());
		}

		FString GetUniqueEmitterName() const
		{
			return Emitter.Emitter != nullptr ? Emitter.Emitter->GetUniqueEmitterName() : FString();
		}
	};

	bool FindCallSite(UNiagaraNodeFunctionCall& FunctionCall, FInputSite& OutSite)
	{
		UNiagaraGraph* Graph = FunctionCall.GetNiagaraGraph();
		if (Graph == nullptr)
		{
			return false;
		}

		OutSite.System = FunctionCall.GetTypedOuter<UNiagaraSystem>();
		OutSite.Emitter = Graph->GetOwningEmitter();
		OutSite.Output = FNiagaraStackGraphUtilities::GetEmitterOutputNodeForStackNode(FunctionCall);
		OutSite.CalledGraph = FunctionCall.GetCalledGraph();
		return (OutSite.System != nullptr || OutSite.Emitter.Emitter != nullptr) && OutSite.Output != nullptr && OutSite.CalledGraph != nullptr;
	}

	bool FindInputSite(UNiagaraNodeFunctionCall& FunctionCall, const FNiagaraVariableBase& Input, FInputSite& OutSite)
	{
		if (!FindCallSite(FunctionCall, OutSite))
		{
			return false;
		}

		const FNiagaraParameterHandle Handle(Input.GetName());
		OutSite.bStatic = OutSite.CalledGraph->IsStaticSwitch(Input).Get(false);
		if (OutSite.bStatic ? FunctionCall.FindStaticSwitchInputPin(Handle.GetName()) == nullptr : !IsModuleInput(FunctionCall, Input, OutSite.MakeConstantResolver()))
		{
			return false;
		}

		OutSite.AliasedHandle = FNiagaraParameterHandle::CreateAliasedModuleParameterHandle(Handle, &FunctionCall);
		return true;
	}

	/** A default wired to a parameter read is a link. Reads can chain, each the fallback of the one before, and may end in a function call. */
	void ReadLinkedDefault(const UEdGraphPin& DefaultPin, FNiagaraScriptCallInputValue& OutDefault)
	{
		// Which link of a chain applies depends on what the stack makes available, so the first one stands for the chain.
		if (DefaultPin.LinkedTo.Num() != 1 || DefaultPin.LinkedTo[0] == nullptr)
		{
			return;
		}

		const UEdGraphPin* LinkedPin = DefaultPin.LinkedTo[0];
		const UEdGraphNode* LinkedNode = LinkedPin->GetOwningNodeUnchecked();
		if (LinkedNode != nullptr && LinkedNode->IsA<UNiagaraNodeParameterMapGet>())
		{
			OutDefault.Mode = ENiagaraScriptCallInputValueMode::Linked;
			OutDefault.LinkedParameter = UEdGraphSchema_Niagara::PinToNiagaraVariable(LinkedPin);
		}
		else if (LinkedNode != nullptr && LinkedNode->IsA<UNiagaraNodeFunctionCall>())
		{
			OutDefault.Mode = ENiagaraScriptCallInputValueMode::Unsupported;
		}
	}

	/** Whether a non-static input's default is a pin of the called script's graph, rather than a binding the script declares for it. */
	bool HasDefaultPin(const FNiagaraVariableBase& Input, const FInputSite& Site)
	{
		FNiagaraScriptVariableBinding DefaultBinding;
		const TOptional<ENiagaraDefaultMode> DefaultMode = Site.CalledGraph->GetDefaultMode(Input, &DefaultBinding);
		return !DefaultMode.IsSet() || *DefaultMode != ENiagaraDefaultMode::Binding || !DefaultBinding.IsValid();
	}

	/** The value a default pin of the called script's graph gives an input of Type; none without a pin. */
	FNiagaraScriptCallInputValue ReadPinDefault(const FNiagaraTypeDefinition& Type, const UEdGraphPin* DefaultPin)
	{
		FNiagaraScriptCallInputValue Default;
		if (DefaultPin == nullptr)
		{
			return Default;
		}

		const UNiagaraNodeInput* DefaultInputNode = DefaultPin->LinkedTo.Num() == 1 && DefaultPin->LinkedTo[0] != nullptr ? Cast<UNiagaraNodeInput>(DefaultPin->LinkedTo[0]->GetOwningNodeUnchecked()) : nullptr;
		if (Type.IsDataInterface())
		{
			if (DefaultInputNode == nullptr)
			{
				ReadLinkedDefault(*DefaultPin, Default);
			}

			if (Default.Mode == ENiagaraScriptCallInputValueMode::None)
			{
				Default.Mode = ENiagaraScriptCallInputValueMode::DataInterface;
				Default.DataInterface = DefaultInputNode != nullptr ? DefaultInputNode->GetDataInterface() : Cast<UNiagaraDataInterface>(Type.GetClass()->GetDefaultObject());
			}
		}
		else if (Type.IsUObject())
		{
			Default.Mode = ENiagaraScriptCallInputValueMode::Object;
			Default.Object = DefaultInputNode != nullptr ? DefaultInputNode->GetObjectAsset().Get() : nullptr;
		}
		else if (!DefaultPin->LinkedTo.IsEmpty())
		{
			ReadLinkedDefault(*DefaultPin, Default);
			if (Default.Mode == ENiagaraScriptCallInputValueMode::None)
			{
				Default.Mode = ENiagaraScriptCallInputValueMode::Unsupported;
			}
		}
		else if (const UScriptStruct* Struct = Type.GetScriptStruct())
		{
			FNiagaraVariable LocalVariable = UEdGraphSchema_Niagara::PinToNiagaraVariable(DefaultPin);
			if (!LocalVariable.IsDataAllocated())
			{
				FNiagaraEditorUtilities::ResetVariableToDefaultValue(LocalVariable);
			}

			if (!LocalVariable.IsDataAllocated())
			{
				LocalVariable.AllocateData();
			}

			// A default pin can outlive a change of its parameter's type, and its bytes are then not the input's.
			if (LocalVariable.GetType().IsSameBaseDefinition(Type) && LocalVariable.GetSizeInBytes() == Struct->GetStructureSize())
			{
				Default.Mode = ENiagaraScriptCallInputValueMode::Local;
				Default.LocalValue.InitializeAs(Struct, LocalVariable.GetData());
			}
			else
			{
				Default.Mode = ENiagaraScriptCallInputValueMode::Unsupported;
			}
		}
		else
		{
			Default.Mode = ENiagaraScriptCallInputValueMode::Unsupported;
		}

		return Default;
	}

	/** The value the called script gives the input when the stack sets none; with bIncludeBranchesCulledBySwitch a culled input gets the first default its script declares. Changes nothing. */
	FNiagaraScriptCallInputValue ReadInputDefault(const UNiagaraNodeFunctionCall& FunctionCall, const FNiagaraVariableBase& Input, const FInputSite& Site, bool bIncludeBranchesCulledBySwitch = true)
	{
		FNiagaraScriptCallInputValue Default;
		const FNiagaraTypeDefinition& Type = Input.GetType();
		if (Site.bStatic)
		{
			const TOptional<int32> SwitchDefault = Site.CalledGraph->GetStaticSwitchDefaultValue(Input);
			const FSharedStruct SwitchValue = SwitchDefault.IsSet() ? FNiagaraEditorUtilities::StaticSwitchDefaultIntToStruct(*SwitchDefault, Type) : FSharedStruct();
			if (SwitchValue.IsValid())
			{
				Default.Mode = ENiagaraScriptCallInputValueMode::Local;
				Default.LocalValue.InitializeAs(SwitchValue.GetScriptStruct(), SwitchValue.GetMemory());
			}

			return Default;
		}

		FNiagaraScriptVariableBinding DefaultBinding;
		const TOptional<ENiagaraDefaultMode> DefaultMode = Site.CalledGraph->GetDefaultMode(Input, &DefaultBinding);
		if (DefaultMode.IsSet() && *DefaultMode == ENiagaraDefaultMode::Binding && DefaultBinding.IsValid())
		{
			Default.Mode = ENiagaraScriptCallInputValueMode::Linked;
			Default.LinkedParameter = FNiagaraVariableBase(Type, DefaultBinding.GetName());
			return Default;
		}

		const UEdGraphPin* DefaultPin = FunctionCall.FindParameterMapDefaultValuePin(Input.GetName(), Site.Output->GetUsage(), Site.MakeConstantResolver(), bIncludeBranchesCulledBySwitch);
		return ReadPinDefault(Type, DefaultPin);
	}

	FNiagaraScriptCallInputValue ReadInputOverride(const UEdGraphPin& OverridePin, const FNiagaraTypeDefinition& Type)
	{
		FNiagaraScriptCallInputValue Value;
		Value.Mode = ENiagaraScriptCallInputValueMode::Unsupported;
		if (OverridePin.LinkedTo.IsEmpty())
		{
			// An unlinked override can only hold a value in its default string, which objects have none of.
			const FNiagaraVariable PinVariable = UEdGraphSchema_Niagara::PinToNiagaraVariable(&OverridePin, false);
			const UScriptStruct* Struct = Type.GetScriptStruct();
			// A pin can outlive a change of its input's type, and its bytes are then not the input's.
			if (!Type.IsUObject() && Struct != nullptr && PinVariable.GetType().IsSameBaseDefinition(Type) && PinVariable.IsDataAllocated() && PinVariable.GetSizeInBytes() == Struct->GetStructureSize())
			{
				Value.Mode = ENiagaraScriptCallInputValueMode::Local;
				Value.LocalValue.InitializeAs(Struct, PinVariable.GetData());
			}

			return Value;
		}

		const UEdGraphNode* LinkedNode = OverridePin.LinkedTo.Num() == 1 && OverridePin.LinkedTo[0] != nullptr ? OverridePin.LinkedTo[0]->GetOwningNodeUnchecked() : nullptr;
		if (const UNiagaraNodeInput* InputNode = Cast<UNiagaraNodeInput>(LinkedNode))
		{
			if (InputNode->GetDataInterface() != nullptr)
			{
				Value.Mode = ENiagaraScriptCallInputValueMode::DataInterface;
				Value.DataInterface = InputNode->GetDataInterface();
			}
			else
			{
				Value.Mode = ENiagaraScriptCallInputValueMode::Object;
				Value.Object = InputNode->GetObjectAsset().Get();
			}
		}
		else if (LinkedNode != nullptr && LinkedNode->IsA<UNiagaraNodeParameterMapGet>())
		{
			Value.Mode = ENiagaraScriptCallInputValueMode::Linked;
			Value.LinkedParameter = UEdGraphSchema_Niagara::PinToNiagaraVariable(OverridePin.LinkedTo[0]);
		}
		else if (const UNiagaraNodeCustomHlsl* ExpressionNode = Cast<UNiagaraNodeCustomHlsl>(LinkedNode))
		{
			Value.Mode = ENiagaraScriptCallInputValueMode::Expression;
			Value.Expression = ExpressionNode->GetCustomHlsl();
		}
		else if (LinkedNode != nullptr && LinkedNode->IsA<UNiagaraNodeFunctionCall>())
		{
			Value.Mode = ENiagaraScriptCallInputValueMode::Dynamic;
		}

		return Value;
	}

	/** The compiler reads such an input from the stack scripts' rapid iteration parameters unless an override replaces it. */
	bool IsRapidIterationInput(const FNiagaraVariableBase& Input, const FInputSite& Site, const FNiagaraScriptCallInputValue& Default)
	{
		return !Site.bStatic && FNiagaraStackGraphUtilities::IsRapidIterationType(Input.GetType()) && Default.Mode == ENiagaraScriptCallInputValueMode::Local;
	}

	FNiagaraVariable MakeRapidIterationParameter(const FNiagaraVariableBase& Input, const FInputSite& Site)
	{
		return FNiagaraStackGraphUtilities::CreateRapidIterationParameter(Site.GetUniqueEmitterName(), Site.Output->GetUsage(), Site.AliasedHandle.GetParameterHandleString(), Input.GetType());
	}

	/** The value the input has now: its override, else its rapid iteration parameter, else its default. Changes nothing. */
	FNiagaraScriptCallInputValue ReadInputValue(UNiagaraNodeFunctionCall& FunctionCall, const FNiagaraVariableBase& Input, const FInputSite& Site, const FNiagaraScriptCallInputValue& Default)
	{
		if (const UEdGraphPin* OverridePin = FNiagaraStackGraphUtilities::GetStackFunctionInputOverridePin(FunctionCall, Site.AliasedHandle))
		{
			return ReadInputOverride(*OverridePin, Input.GetType());
		}

		FNiagaraScriptCallInputValue Value = Default;
		if (IsRapidIterationInput(Input, Site, Default))
		{
			TArray<TWeakObjectPtr<UNiagaraScript>> AffectedScripts;
			FNiagaraStackGraphUtilities::FindAffectedScripts(Site.System, Site.Emitter, FunctionCall, AffectedScripts);
			for (const TWeakObjectPtr<UNiagaraScript>& AffectedScript : AffectedScripts)
			{
				UNiagaraScript* Script = AffectedScript.Get();
				if (Script != nullptr && Script->IsEquivalentUsage(Site.Output->GetUsage()) && Script->GetUsageId() == Site.Output->GetUsageId())
				{
					Script->RapidIterationParameters.CopyParameterData(MakeRapidIterationParameter(Input, Site), Value.LocalValue.GetMutableMemory());
					break;
				}
			}
		}

		return Value;
	}

	/** Leaves DynamicInput unset: naming the call needs the system its handle is issued for. */
	TOptional<FNiagaraScriptCallInputValue> GetInputValue(UNiagaraNodeFunctionCall& FunctionCall, const FNiagaraVariableBase& Input)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE_ON_CHANNEL(UE::Niagara::AssetOperations::GetInputValue, NiagaraChannel);

		FInputSite Site;
		if (!FindInputSite(FunctionCall, Input, Site))
		{
			return TOptional<FNiagaraScriptCallInputValue>();
		}

		return ReadInputValue(FunctionCall, Input, Site, ReadInputDefault(FunctionCall, Input, Site));
	}

	bool DiffersFromDefault(const FNiagaraScriptCallInputValue& Value, const FNiagaraScriptCallInputValue& Default)
	{
		if (Default.Mode == ENiagaraScriptCallInputValueMode::None)
		{
			return false;
		}

		if (Value.Mode != Default.Mode)
		{
			return true;
		}

		switch (Value.Mode)
		{
		case ENiagaraScriptCallInputValueMode::Local:
			return Value.LocalValue.IsValid() && Default.LocalValue.IsValid() && !FNiagaraEditorUtilities::DataMatches(FConstStructView(Value.LocalValue.GetScriptStruct(), Value.LocalValue.GetMemory()), FConstStructView(Default.LocalValue.GetScriptStruct(), Default.LocalValue.GetMemory()));
		case ENiagaraScriptCallInputValueMode::Linked:
			return Value.LinkedParameter != Default.LinkedParameter;
		case ENiagaraScriptCallInputValueMode::DataInterface:
			return Value.DataInterface != Default.DataInterface && (Value.DataInterface == nullptr || !Value.DataInterface->Equals(Default.DataInterface));
		case ENiagaraScriptCallInputValueMode::Object:
			return Value.Object != Default.Object;
		default:
			return false;
		}
	}

	/** Whether a reset would change the input. */
	bool CanReset(UNiagaraNodeFunctionCall& FunctionCall, const FNiagaraVariableBase& Input, const FInputSite& Site, const FNiagaraScriptCallInputValue& Default)
	{
		const FNiagaraScriptCallInputValue Value = ReadInputValue(FunctionCall, Input, Site, Default);
		if (Value.Mode == ENiagaraScriptCallInputValueMode::Unsupported && Default.Mode != ENiagaraScriptCallInputValueMode::None)
		{
			// An unsupported override and an unsupported default read the same, and only the override is there to remove.
			return FNiagaraStackGraphUtilities::GetStackFunctionInputOverridePin(FunctionCall, Site.AliasedHandle) != nullptr;
		}

		return DiffersFromDefault(Value, Default);
	}

	/** ResetInput for an input whose site and default are already read. */
	bool ResetInput(UNiagaraNodeFunctionCall& FunctionCall, const FNiagaraVariableBase& Input, const FInputSite& Site, const FNiagaraScriptCallInputValue& Default, bool bShouldTransact, UNiagaraSystem* HandleSystem);

	void RemoveInputOverride(UNiagaraNodeFunctionCall& FunctionCall, const FInputSite& Site)
	{
		UEdGraphPin* OverridePin = FNiagaraStackGraphUtilities::GetStackFunctionInputOverridePin(FunctionCall, Site.AliasedHandle);
		if (OverridePin == nullptr)
		{
			return;
		}

		FNiagaraStackGraphUtilities::RemoveNodesForStackFunctionInputOverridePin(*OverridePin);
		UNiagaraNode* OverrideNode = CastChecked<UNiagaraNode>(OverridePin->GetOwningNode());
		OverrideNode->Modify();
		OverrideNode->RemovePin(OverridePin);
	}

	void SetObjectOverride(UNiagaraNodeFunctionCall& FunctionCall, const FNiagaraVariableBase& Input, const FInputSite& Site, UObject* Object)
	{
		UClass* ObjectClass = Input.GetType().GetClass();
		UEdGraphPin& OverridePin = FNiagaraStackGraphUtilities::GetOrCreateStackFunctionInputOverridePin(FunctionCall, Site.AliasedHandle, FNiagaraTypeDefinition(ObjectClass), FGuid(), FGuid());
		FNiagaraStackGraphUtilities::RemoveNodesForStackFunctionInputOverridePin(OverridePin);
		FNiagaraStackGraphUtilities::SetObjectAssetValueForFunctionInput(OverridePin, ObjectClass, Site.AliasedHandle.GetParameterHandleString().ToString(), Object);
	}

	/** A new override data interface of Source's class, holding a copy of it. */
	UNiagaraDataInterface* SetDataInterfaceOverride(UNiagaraNodeFunctionCall& FunctionCall, const FNiagaraVariableBase& Input, const FInputSite& Site, const UNiagaraDataInterface& Source)
	{
		const FGuid VariableId = Site.CalledGraph->GetScriptVariableGuid(Input).Get(FGuid());
		UEdGraphPin& OverridePin = FNiagaraStackGraphUtilities::GetOrCreateStackFunctionInputOverridePin(FunctionCall, Site.AliasedHandle, Input.GetType(), VariableId, FGuid());
		FNiagaraStackGraphUtilities::RemoveNodesForStackFunctionInputOverridePin(OverridePin);
		UNiagaraDataInterface* OverrideDataInterface = nullptr;
		FNiagaraStackGraphUtilities::SetDataInterfaceValueForFunctionInput(OverridePin, Source.GetClass(), Site.AliasedHandle.GetParameterHandleString().ToString(), OverrideDataInterface);
		if (OverrideDataInterface != nullptr)
		{
			Source.CopyTo(OverrideDataInterface);
		}

		return OverrideDataInterface;
	}

	UNiagaraDataInterface* FindOverrideDataInterface(UNiagaraNodeFunctionCall& FunctionCall, const FInputSite& Site)
	{
		const UEdGraphPin* OverridePin = FNiagaraStackGraphUtilities::GetStackFunctionInputOverridePin(FunctionCall, Site.AliasedHandle);
		const UEdGraphNode* LinkedNode = OverridePin != nullptr && OverridePin->LinkedTo.Num() == 1 && OverridePin->LinkedTo[0] != nullptr ? OverridePin->LinkedTo[0]->GetOwningNodeUnchecked() : nullptr;
		const UNiagaraNodeInput* InputNode = Cast<UNiagaraNodeInput>(LinkedNode);
		return InputNode != nullptr ? InputNode->GetDataInterface() : nullptr;
	}

	/** An input whose value comes from its override no longer reads its rapid iteration parameter, so the stack scripts drop it. */
	void RemoveInputRapidIterationValues(UNiagaraNodeFunctionCall& FunctionCall, const FNiagaraVariableBase& Input, const FInputSite& Site, const FNiagaraScriptCallInputValue& Default)
	{
		if (!IsRapidIterationInput(Input, Site, Default))
		{
			return;
		}

		const FNiagaraVariable RapidParameter = MakeRapidIterationParameter(Input, Site);
		TArray<TWeakObjectPtr<UNiagaraScript>> AffectedScripts;
		FNiagaraStackGraphUtilities::FindAffectedScripts(Site.System, Site.Emitter, FunctionCall, AffectedScripts);
		for (const TWeakObjectPtr<UNiagaraScript>& AffectedScript : AffectedScripts)
		{
			if (UNiagaraScript* Script = AffectedScript.Get())
			{
				Script->Modify();
				Script->RapidIterationParameters.RemoveParameter(RapidParameter);
			}
		}
	}

	/** The input's override pin with nothing wired to it, for a source that is wired in next. */
	UEdGraphPin& ClearInputOverride(UNiagaraNodeFunctionCall& FunctionCall, const FNiagaraVariableBase& Input, const FInputSite& Site)
	{
		UEdGraphPin* OverridePin = FNiagaraStackGraphUtilities::GetStackFunctionInputOverridePin(FunctionCall, Site.AliasedHandle);
		// A pin can outlive a change of its input's type, and the source has to be wired to a pin of the input's type.
		if (OverridePin != nullptr && !UEdGraphSchema_Niagara::PinToTypeDefinition(OverridePin).IsSameBaseDefinition(Input.GetType()))
		{
			RemoveInputOverride(FunctionCall, Site);
			OverridePin = nullptr;
		}

		if (OverridePin == nullptr)
		{
			const FGuid VariableId = Site.CalledGraph->GetScriptVariableGuid(Input).Get(FGuid());
			OverridePin = &FNiagaraStackGraphUtilities::GetOrCreateStackFunctionInputOverridePin(FunctionCall, Site.AliasedHandle, Input.GetType(), VariableId, FGuid());
		}
		else
		{
			FNiagaraStackGraphUtilities::RemoveNodesForStackFunctionInputOverridePin(*OverridePin);
		}

		RemoveInputRapidIterationValues(FunctionCall, Input, Site, ReadInputDefault(FunctionCall, Input, Site));
		return *OverridePin;
	}

	/** The type of the value a dynamic input script returns; invalid when its graph does not return exactly one. */
	FNiagaraTypeDefinition GetDynamicInputReturnType(const UNiagaraScript& Script, const FGuid& Version)
	{
		const UNiagaraScriptSource* Source = Cast<UNiagaraScriptSource>(Script.GetSource(Version.IsValid() ? Version : Script.GetExposedVersion().VersionGuid));
		TArray<UNiagaraNodeOutput*> OutputNodes;
		if (Source != nullptr && Source->NodeGraph != nullptr)
		{
			Source->NodeGraph->GetNodesOfClass<UNiagaraNodeOutput>(OutputNodes);
		}

		FPinCollectorArray ReturnPins;
		if (OutputNodes.Num() == 1)
		{
			OutputNodes[0]->GetInputPins(ReturnPins);
		}

		return ReturnPins.Num() == 1 ? UEdGraphSchema_Niagara::PinToTypeDefinition(ReturnPins[0]) : FNiagaraTypeDefinition();
	}

	struct FInputStorage
	{
		TArray<UNiagaraScript*> Scripts;
		FNiagaraVariable RapidParameter;
		FString PinDefault;
		FGuid VariableId;
		TOptional<FGuid> RapidParameterGuid;
		bool bRapidIteration = false;
		bool bStatic = false;
	};

	bool GetInputStorage(UNiagaraNodeFunctionCall& FunctionCall, const FNiagaraVariableBase& Input, FConstStructView Value, FInputStorage& Storage)
	{
		FInputSite Site;
		if (!Value.IsValid() || Value.GetScriptStruct() != Input.GetType().GetScriptStruct() || !FindInputSite(FunctionCall, Input, Site))
		{
			return false;
		}

		UNiagaraSystem* System = Site.System;
		const FVersionedNiagaraEmitter& Emitter = Site.Emitter;
		Storage.bStatic = Site.bStatic;
		Storage.VariableId = Site.CalledGraph->GetScriptVariableGuid(Input).Get(FGuid());
		Storage.bRapidIteration = IsRapidIterationInput(Input, Site, ReadInputDefault(FunctionCall, Input, Site));
		if (Storage.bRapidIteration)
		{
			if (TOptional<FNiagaraVariableMetaData> MetaData = GetInputMetaData(FunctionCall, Input))
			{
				Storage.RapidParameterGuid = MetaData->GetVariableGuid();
			}

			TArray<TWeakObjectPtr<UNiagaraScript>> AffectedScripts;
			FNiagaraStackGraphUtilities::FindAffectedScripts(System, Emitter, FunctionCall, AffectedScripts);
			for (TWeakObjectPtr<UNiagaraScript> Script : AffectedScripts)
			{
				Storage.Scripts.Add(Script.Get());
			}

			Storage.RapidParameter = MakeRapidIterationParameter(Input, Site);
			return !Storage.Scripts.IsEmpty();
		}

		FNiagaraVariable LocalValue(Input);
		LocalValue.SetData(Value.GetMemory());
		return GetDefault<UEdGraphSchema_Niagara>()->TryGetPinDefaultValueFromNiagaraVariable(LocalValue, Storage.PinDefault);
	}

	bool ValidateInputLocalValue(UNiagaraNodeFunctionCall& FunctionCall, const FNiagaraVariableBase& Input, FConstStructView Value)
	{
		FInputStorage Storage;
		return GetInputStorage(FunctionCall, Input, Value, Storage);
	}
}

TOptional<FNiagaraVariableMetaData> Private::GetInputMetaData(const UNiagaraNodeFunctionCall& FunctionCall, const FNiagaraVariableBase& Input)
{
	if (FunctionCall.IsA<UNiagaraNodeAssignment>())
	{
		const FNiagaraVariableBase AssignmentTarget(Input.GetType(), FNiagaraParameterHandle(Input.GetName()).GetName());
		if (FNiagaraConstants::IsNiagaraConstant(AssignmentTarget))
		{
			const FNiagaraVariableMetaData* MetaData = FNiagaraConstants::GetConstantMetaData(AssignmentTarget);
			return MetaData != nullptr ? TOptional<FNiagaraVariableMetaData>(*MetaData) : TOptional<FNiagaraVariableMetaData>();
		}

		const INiagaraParameterDefinitionsSubscriber* DefinitionsSubscriber = Private::FindDefinitionsSubscriber(FunctionCall);
		const TArray<UNiagaraParameterDefinitions*> SubscribedDefinitions = DefinitionsSubscriber != nullptr ? FNiagaraEditorUtilities::DowncastParameterDefinitionsBaseArray(DefinitionsSubscriber->GetSubscribedParameterDefinitions()) : TArray<UNiagaraParameterDefinitions*>();
		for (const UNiagaraParameterDefinitions* Definitions : SubscribedDefinitions)
		{
			for (const UNiagaraScriptVariable* Variable : Definitions->GetParametersConst())
			{
				if (Variable->Variable.GetName() == AssignmentTarget.GetName() && Variable->Variable.GetType() == AssignmentTarget.GetType())
				{
					return Variable->Metadata;
				}
			}
		}

		return TOptional<FNiagaraVariableMetaData>();
	}

	const UNiagaraScriptSource* FunctionSource = FunctionCall.FunctionScript != nullptr ? FunctionCall.GetFunctionScriptSource() : nullptr;
	if (FunctionSource != nullptr && FunctionSource->NodeGraph != nullptr)
	{
		return FunctionSource->NodeGraph->GetMetaData(Input);
	}

	return TOptional<FNiagaraVariableMetaData>();
}

bool Private::SetLocalInputValue(UNiagaraNodeFunctionCall& FunctionCall, const FNiagaraVariableBase& Input, FConstStructView Value, bool bShouldTransact, UNiagaraSystem* HandleSystem)
{
	TRACE_CPUPROFILER_EVENT_SCOPE_ON_CHANNEL(UE::Niagara::AssetOperations::SetLocalInputValue, NiagaraChannel);

	Private::FInputStorage Storage;
	if (!Private::GetInputStorage(FunctionCall, Input, Value, Storage))
	{
		return false;
	}

	const FScopedTransaction Transaction(Private::MakeInputTransactionText(NSLOCTEXT("Niagara", "UpdateInputLocalValue", "Update input local value"), FunctionCall, Input), bShouldTransact);
	const FNiagaraParameterHandle Aliased = FNiagaraParameterHandle::CreateAliasedModuleParameterHandle(FNiagaraParameterHandle(Input.GetName()), &FunctionCall);
	UEdGraphPin* OverridePin = FNiagaraStackGraphUtilities::GetStackFunctionInputOverridePin(FunctionCall, Aliased);
	bool bGraphNeedsRelayout = false;
	if (OverridePin != nullptr && !OverridePin->LinkedTo.IsEmpty())
	{
		UEdGraphPin* ReadPin = FNiagaraStackGraphUtilities::GetLinkedValueHandleForFunctionInput(*OverridePin);
		UNiagaraNodeParameterMapGet* MapGet = ReadPin ? Cast<UNiagaraNodeParameterMapGet>(ReadPin->GetOwningNode()) : nullptr;
		if (MapGet != nullptr)
		{
			OverridePin->GetOwningNode()->Modify();
			OverridePin->BreakAllPinLinks(true);
			if (ReadPin->LinkedTo.IsEmpty())
			{
				MapGet->RemovePin(ReadPin);
				MapGet->MarkNodeRequiresSynchronization(TEXT("Input parameter read removed"), true);
				TArray<UEdGraphPin*> Outputs;
				MapGet->GetOutputPins(Outputs);
				if (Outputs.Num() == 1 && MapGet->IsAddPin(Outputs[0]))
				{
					MapGet->GetNiagaraGraph()->RemoveNode(MapGet);
				}
			}
		}
		else
		{
			FNiagaraStackGraphUtilities::RemoveNodesForStackFunctionInputOverridePin(*OverridePin);
		}

		bGraphNeedsRelayout = true;
	}

	if (Storage.bRapidIteration)
	{
		if (OverridePin != nullptr)
		{
			UNiagaraNode* OverrideNode = CastChecked<UNiagaraNode>(OverridePin->GetOwningNode());
			OverrideNode->Modify();
			OverrideNode->RemovePin(OverridePin);
			OverrideNode->MarkNodeRequiresSynchronization(TEXT("Input override removed"), true);
			bGraphNeedsRelayout = true;
		}

		for (UNiagaraScript* Script : Storage.Scripts)
		{
			Script->Modify();
			Script->RapidIterationParameters.SetParameterData(Value.GetMemory(), Storage.RapidParameter, true);
			if (Storage.RapidParameterGuid.IsSet())
			{
				Script->RapidIterationParameters.ParameterGuidMapping.Add(Storage.RapidParameter, Storage.RapidParameterGuid.GetValue());
			}

			if (Input.GetType().IsStatic())
			{
				CastChecked<UNiagaraScriptSource>(Script->GetLatestSource())->NodeGraph->NotifyGraphNeedsRecompile();
			}
		}
	}
	else
	{
		// A pin can outlive a change of its input's type, and the value has to go into a pin of the input's type; a static switch pin on the call is never replaced.
		if (OverridePin != nullptr && !Storage.bStatic && OverridePin->GetOwningNode() != &FunctionCall && !UEdGraphSchema_Niagara::PinToTypeDefinition(OverridePin).IsSameBaseDefinition(Input.GetType()))
		{
			UNiagaraNode* OverrideNode = CastChecked<UNiagaraNode>(OverridePin->GetOwningNode());
			OverrideNode->Modify();
			OverrideNode->RemovePin(OverridePin);
			OverridePin = nullptr;
		}

		if (OverridePin == nullptr && !Storage.bStatic)
		{
			OverridePin = &FNiagaraStackGraphUtilities::GetOrCreateStackFunctionInputOverridePin(FunctionCall, Aliased, Input.GetType(), Storage.VariableId, FGuid());
			bGraphNeedsRelayout = true;
		}

		if (OverridePin == nullptr)
		{
			return false;
		}

		OverridePin->Modify();
		OverridePin->DefaultValue = Storage.PinDefault;
		CastChecked<UNiagaraNode>(OverridePin->GetOwningNode())->MarkNodeRequiresSynchronization(TEXT("OverridePin Default Value Changed"), true);
	}

	if (bGraphNeedsRelayout)
	{
		FNiagaraStackGraphUtilities::RelayoutGraph(*FunctionCall.GetNiagaraGraph());
	}

	Private::BroadcastInputValueChanged(HandleSystem, FunctionCall, Input);
	return true;
}

bool Private::SetObjectInputValue(UNiagaraNodeFunctionCall& FunctionCall, const FNiagaraVariableBase& Input, UObject* Object, bool bShouldTransact, UNiagaraSystem* HandleSystem)
{
	TRACE_CPUPROFILER_EVENT_SCOPE_ON_CHANNEL(UE::Niagara::AssetOperations::SetObjectInputValue, NiagaraChannel);

	const FNiagaraTypeDefinition& Type = Input.GetType();
	const UClass* ObjectClass = Type.GetClass();
	Private::FInputSite Site;
	if (!Type.IsUObject() || Type.IsDataInterface() || ObjectClass == nullptr || (Object != nullptr && !Object->IsA(ObjectClass)) || !Private::FindInputSite(FunctionCall, Input, Site))
	{
		return false;
	}

	const FScopedTransaction Transaction(Private::MakeInputTransactionText(NSLOCTEXT("Niagara", "SetInputObject", "Set input object"), FunctionCall, Input), bShouldTransact);
	const UEdGraphPin* OverridePin = FNiagaraStackGraphUtilities::GetStackFunctionInputOverridePin(FunctionCall, Site.AliasedHandle);
	UEdGraphNode* LinkedNode = OverridePin != nullptr && OverridePin->LinkedTo.Num() == 1 && OverridePin->LinkedTo[0] != nullptr ? OverridePin->LinkedTo[0]->GetOwningNodeUnchecked() : nullptr;
	UNiagaraNodeInput* InputNode = Cast<UNiagaraNodeInput>(LinkedNode);
	if (InputNode != nullptr && InputNode->GetDataInterface() == nullptr)
	{
		// The node is kept, so whatever holds it stays valid.
		InputNode->Modify();
		InputNode->SetObjectAsset(Object);
	}
	else
	{
		Private::SetObjectOverride(FunctionCall, Input, Site, Object);
		FNiagaraStackGraphUtilities::RelayoutGraph(*FunctionCall.GetNiagaraGraph());
	}

	StackAssetOperationsPrivate::CompleteObjectInputChange(Site.System, FunctionCall, Input);
	Private::BroadcastInputValueChanged(HandleSystem, FunctionCall, Input);
	return true;
}

bool Private::SetDataInterfaceInputValue(UNiagaraNodeFunctionCall& FunctionCall, const FNiagaraVariableBase& Input, const UNiagaraDataInterface& Source, bool bShouldTransact, UNiagaraSystem* HandleSystem)
{
	TRACE_CPUPROFILER_EVENT_SCOPE_ON_CHANNEL(UE::Niagara::AssetOperations::SetDataInterfaceInputValue, NiagaraChannel);

	const UClass* InputClass = Input.GetType().GetClass();
	Private::FInputSite Site;
	// Data interface types are only assignable to their own class, so a subclass would wire a mistyped value into the input.
	if (!Input.GetType().IsDataInterface() || InputClass == nullptr || Source.GetClass() != InputClass || !Private::FindInputSite(FunctionCall, Input, Site))
	{
		return false;
	}

	UNiagaraDataInterface* OverrideDataInterface = Private::FindOverrideDataInterface(FunctionCall, Site);
	const bool bKeepOverride = OverrideDataInterface != nullptr && OverrideDataInterface->GetClass() == InputClass;
	if (bKeepOverride && OverrideDataInterface->Equals(&Source))
	{
		return true;
	}

	const FScopedTransaction Transaction(Private::MakeInputTransactionText(NSLOCTEXT("Niagara", "SetInputDataInterface", "Set input data interface"), FunctionCall, Input), bShouldTransact);
	if (bKeepOverride)
	{
		// The override is kept, so whatever holds it stays valid.
		OverrideDataInterface->Modify();
		Source.CopyTo(OverrideDataInterface);
	}
	else
	{
		OverrideDataInterface = Private::SetDataInterfaceOverride(FunctionCall, Input, Site, Source);
		FNiagaraStackGraphUtilities::RelayoutGraph(*FunctionCall.GetNiagaraGraph());
	}

	// An emitter edited as an asset has no owning system; its view updates the system it previews.
	if (Site.System != nullptr && OverrideDataInterface != nullptr)
	{
		PropagateDataObjectChange(*Site.System, MakeArrayView(&OverrideDataInterface, 1));
	}

	Private::BroadcastInputValueChanged(HandleSystem, FunctionCall, Input);
	return true;
}

bool Private::SetExpressionInputValue(UNiagaraNodeFunctionCall& FunctionCall, const FNiagaraVariableBase& Input, const FString& Expression, bool bShouldTransact, UNiagaraSystem* HandleSystem)
{
	TRACE_CPUPROFILER_EVENT_SCOPE_ON_CHANNEL(UE::Niagara::AssetOperations::SetExpressionInputValue, NiagaraChannel);

	Private::FInputSite Site;
	if (Input.GetType().IsUObject() || !Private::FindInputSite(FunctionCall, Input, Site) || Site.bStatic)
	{
		return false;
	}

	const FScopedTransaction Transaction(Private::MakeInputTransactionText(NSLOCTEXT("Niagara", "SetInputExpression", "Set input expression"), FunctionCall, Input), bShouldTransact);
	UEdGraphPin& OverridePin = Private::ClearInputOverride(FunctionCall, Input, Site);
	UNiagaraNodeCustomHlsl* ExpressionNode = nullptr;
	FNiagaraStackGraphUtilities::SetCustomExpressionForFunctionInput(OverridePin, Expression, ExpressionNode);
	FNiagaraStackGraphUtilities::RelayoutGraph(*FunctionCall.GetNiagaraGraph());
	Private::BroadcastInputValueChanged(HandleSystem, FunctionCall, Input);
	return true;
}

namespace Private
{
	bool CanSetDynamicInputValue(UNiagaraSystem& System, UNiagaraNodeFunctionCall& FunctionCall, const FNiagaraVariableBase& Input, const UNiagaraScript& Script, const FGuid& Version, const FGuid& NodeId, const FString& CallName, FText& OutReason)
	{
		const FText InputName = FText::FromName(FNiagaraParameterHandle(Input.GetName()).GetName());
		FInputSite Site;
		if (!FindInputSite(FunctionCall, Input, Site))
		{
			OutReason = FText::Format(LOCTEXT("DynamicInputTargetMissing", "'{0}' does not declare the input {1}."), FText::FromString(FunctionCall.GetFunctionName()), InputName);
			return false;
		}

		if (Site.bStatic)
		{
			OutReason = FText::Format(LOCTEXT("DynamicInputOnStaticSwitch", "{0} is a static switch, which takes no dynamic input."), InputName);
			return false;
		}

		// Assets call function scripts as dynamic inputs too, though the stack's menu offers only dynamic input scripts.
		if (Script.GetUsage() != ENiagaraScriptUsage::DynamicInput && Script.GetUsage() != ENiagaraScriptUsage::Function)
		{
			OutReason = FText::Format(LOCTEXT("NotDynamicInputScript", "'{0}' is not a dynamic input script."), FText::FromString(Script.GetPathName()));
			return false;
		}

		const FVersionedNiagaraEmitterData* EmitterData = Site.Emitter.Emitter != nullptr ? Site.Emitter.GetEmitterData() : nullptr;
		if (!Script.IsAsset() && !StackAssetOperationsPrivate::IsScratchPadOf(Script, System, EmitterData))
		{
			OutReason = FText::Format(LOCTEXT("DynamicInputNotOwned", "'{0}' is neither a dynamic input asset nor one of the scratch pads of '{1}' or of the input's emitter; make it a scratch pad of this system, or a dynamic input asset to share it between systems."), FText::FromString(Script.GetPathName()), FText::FromString(System.GetPathName()));
			return false;
		}

		if (!StackAssetOperationsPrivate::HasScriptVersion(Script, Version, OutReason))
		{
			return false;
		}

		const FNiagaraTypeDefinition ReturnType = GetDynamicInputReturnType(Script, Version);
		if (!ReturnType.IsValid() || !StackAssetOperationsPrivate::CanInputTakeType(ReturnType, Input.GetType()))
		{
			OutReason = FText::Format(LOCTEXT("DynamicInputTypeMismatch", "'{0}' returns {1}, which the input {2} of type {3} cannot take."), FText::FromString(Script.GetName()), ReturnType.IsValid() ? ReturnType.GetNameText() : LOCTEXT("NoSingleReturn", "no single value"), InputName, Input.GetType().GetNameText());
			return false;
		}

		return StackAssetOperationsPrivate::CanUseNodeId(FunctionCall.GetNiagaraGraph(), NodeId, OutReason) && StackAssetOperationsPrivate::CanUseCallName(CallName, OutReason);
	}
}

UNiagaraNodeFunctionCall* Private::SetDynamicInputValue(UNiagaraNodeFunctionCall& FunctionCall, const FNiagaraVariableBase& Input, UNiagaraScript& Script, const FSetDynamicInputOptions& Options, const FString& SuggestedName, bool bShouldTransact, UNiagaraSystem* HandleSystem)
{
	TRACE_CPUPROFILER_EVENT_SCOPE_ON_CHANNEL(UE::Niagara::AssetOperations::SetDynamicInputValue, NiagaraChannel);

	Private::FInputSite Site;
	if (!Private::FindInputSite(FunctionCall, Input, Site) || Site.bStatic)
	{
		return nullptr;
	}

	const FScopedTransaction Transaction(Private::MakeInputTransactionText(NSLOCTEXT("Niagara", "SetInputDynamicInput", "Set input dynamic input"), FunctionCall, Input), bShouldTransact);
	UEdGraphPin& OverridePin = Private::ClearInputOverride(FunctionCall, Input, Site);
	UNiagaraNodeFunctionCall* DynamicInput = nullptr;
	FNiagaraStackGraphUtilities::SetDynamicInputForFunctionInput(OverridePin, &Script, DynamicInput, FGuid(), SuggestedName, Options.Version);
	if (DynamicInput != nullptr)
	{
		StackAssetOperationsPrivate::ApplyCallIdentity(*DynamicInput, Options.CallName, Options.NodeId);
		Private::ApplyInputDefaults(*DynamicInput);
	}

	FNiagaraStackGraphUtilities::RelayoutGraph(*FunctionCall.GetNiagaraGraph());
	Private::BroadcastInputValueChanged(HandleSystem, FunctionCall, Input);
	return DynamicInput;
}

bool Private::SetLinkedInputValue(UNiagaraNodeFunctionCall& FunctionCall, const FNiagaraVariableBase& Input, const FNiagaraVariableBase& Parameter, bool bShouldTransact, UNiagaraSystem& System)
{
	TRACE_CPUPROFILER_EVENT_SCOPE_ON_CHANNEL(UE::Niagara::AssetOperations::SetLinkedInputValue, NiagaraChannel);

	Private::FInputSite Site;
	if (!Private::FindInputSite(FunctionCall, Input, Site) || Site.bStatic)
	{
		return false;
	}

	const FScopedTransaction Transaction(Private::MakeInputTransactionText(NSLOCTEXT("Niagara", "UpdateLinkedInputValue", "Update linked input value"), FunctionCall, Input), bShouldTransact);
	const FNiagaraScriptCallInputValue Default = Private::ReadInputDefault(FunctionCall, Input, Site);
	Private::RemoveInputOverride(FunctionCall, Site);
	Private::RemoveInputRapidIterationValues(FunctionCall, Input, Site, Default);
	// The script reads its default link without an override.
	if (Default.Mode != ENiagaraScriptCallInputValueMode::Linked || Default.LinkedParameter != Parameter)
	{
		const FGuid VariableId = Site.CalledGraph->GetScriptVariableGuid(Input).Get(FGuid());
		UEdGraphPin& OverridePin = FNiagaraStackGraphUtilities::GetOrCreateStackFunctionInputOverridePin(FunctionCall, Site.AliasedHandle, Input.GetType(), VariableId, FGuid());
		TSet<FNiagaraVariableBase> KnownParameters;
		FNiagaraStackGraphUtilities::GetParametersForContext(OverridePin.GetOwningNode()->GetGraph(), System, KnownParameters);
		FNiagaraStackGraphUtilities::SetLinkedParameterValueForFunctionInput(OverridePin, Parameter, KnownParameters);
		const FGuid LinkedOutputId = FNiagaraStackGraphUtilities::GetScriptVariableIdForLinkedModuleParameter(Parameter, *FunctionCall.GetNiagaraGraph());
		if (LinkedOutputId.IsValid())
		{
			FunctionCall.UpdateInputNameBinding(LinkedOutputId, Parameter.GetName());
		}
	}

	FNiagaraStackGraphUtilities::RelayoutGraph(*FunctionCall.GetNiagaraGraph());
	Private::BroadcastInputValueChanged(&System, FunctionCall, Input);
	return true;
}

bool Private::CanResetInput(UNiagaraNodeFunctionCall& FunctionCall, const FNiagaraVariableBase& Input, bool bIncludeBranchesCulledBySwitch)
{
	TRACE_CPUPROFILER_EVENT_SCOPE_ON_CHANNEL(UE::Niagara::AssetOperations::CanResetInput, NiagaraChannel);

	Private::FInputSite Site;
	if (!Private::FindInputSite(FunctionCall, Input, Site))
	{
		return false;
	}

	const FNiagaraScriptCallInputValue Default = Private::ReadInputDefault(FunctionCall, Input, Site, bIncludeBranchesCulledBySwitch);
	return Private::CanReset(FunctionCall, Input, Site, Default);
}

bool Private::ResetInput(UNiagaraNodeFunctionCall& FunctionCall, const FNiagaraVariableBase& Input, bool bShouldTransact, UNiagaraSystem* HandleSystem)
{
	TRACE_CPUPROFILER_EVENT_SCOPE_ON_CHANNEL(UE::Niagara::AssetOperations::ResetInput, NiagaraChannel);

	Private::FInputSite Site;
	if (!Private::FindInputSite(FunctionCall, Input, Site))
	{
		return false;
	}

	return Private::ResetInput(FunctionCall, Input, Site, Private::ReadInputDefault(FunctionCall, Input, Site), bShouldTransact, HandleSystem);
}

bool Private::ResetInput(UNiagaraNodeFunctionCall& FunctionCall, const FNiagaraVariableBase& Input, const FInputSite& Site, const FNiagaraScriptCallInputValue& Default, bool bShouldTransact, UNiagaraSystem* HandleSystem)
{
	if (!Private::CanReset(FunctionCall, Input, Site, Default))
	{
		return false;
	}

	const FScopedTransaction Transaction(Private::MakeInputTransactionText(NSLOCTEXT("Niagara", "ResetInputToDefault", "Reset input to default"), FunctionCall, Input), bShouldTransact);
	if (Default.Mode == ENiagaraScriptCallInputValueMode::Local)
	{
		return SetLocalInputValue(FunctionCall, Input, FConstStructView(Default.LocalValue.GetScriptStruct(), Default.LocalValue.GetMemory()), false, HandleSystem);
	}

	if (Default.Mode == ENiagaraScriptCallInputValueMode::Object)
	{
		Private::SetObjectOverride(FunctionCall, Input, Site, Default.Object);
	}
	else
	{
		Private::RemoveInputOverride(FunctionCall, Site);
	}

	FNiagaraStackGraphUtilities::RelayoutGraph(*FunctionCall.GetNiagaraGraph());
	// An object input reset to a binding still drops the object its instances were built with.
	if (Input.GetType().IsUObject() && !Input.GetType().IsDataInterface())
	{
		StackAssetOperationsPrivate::CompleteObjectInputChange(Site.System, FunctionCall, Input);
	}
	Private::BroadcastInputValueChanged(HandleSystem, FunctionCall, Input);
	return true;
}

bool Private::CanResetInputToBase(UNiagaraNodeFunctionCall& FunctionCall, const FNiagaraVariableBase& Input)
{
	TRACE_CPUPROFILER_EVENT_SCOPE_ON_CHANNEL(UE::Niagara::AssetOperations::CanResetInputToBase, NiagaraChannel);

	Private::FInputSite Site;
	if (!Private::FindCallSite(FunctionCall, Site) || !StackAssetOperationsPrivate::IsInheritedModule(FunctionCall, Site.Emitter, Site.Output))
	{
		return false;
	}
	const FNiagaraParameterHandle Handle(Input.GetName());
	return FNiagaraScriptMergeManager::Get()->IsModuleInputDifferentFromBase(Site.Emitter, Site.Emitter.GetEmitterData()->GetParent(), Site.Output->GetUsage(), Site.Output->GetUsageId(),
		FunctionCall.NodeGuid, FNiagaraVariableBase(Input.GetType(), Handle.GetName()));
}

bool Private::ResetInputToBase(UNiagaraNodeFunctionCall& FunctionCall, const FNiagaraVariableBase& Input, bool bShouldTransact, UNiagaraSystem* HandleSystem)
{
	TRACE_CPUPROFILER_EVENT_SCOPE_ON_CHANNEL(UE::Niagara::AssetOperations::ResetInputToBase, NiagaraChannel);

	Private::FInputSite Site;
	if (!CanResetInputToBase(FunctionCall, Input) || !Private::FindCallSite(FunctionCall, Site) || !StackAssetOperationsPrivate::IsInheritedModule(FunctionCall, Site.Emitter, Site.Output))
	{
		return false;
	}
	UNiagaraScript* OwningScript = Site.Emitter.GetEmitterData()->GetScript(Site.Output->GetUsage(), Site.Output->GetUsageId());
	if (OwningScript == nullptr)
	{
		return false;
	}

	const FScopedTransaction Transaction(Private::MakeInputTransactionText(NSLOCTEXT("Niagara", "ResetInputToBase", "Reset input to the parent emitter"), FunctionCall, Input), bShouldTransact);
	TArray<FNiagaraVariable> OriginalParameters;
	OwningScript->RapidIterationParameters.GetParameters(OriginalParameters);
	const FNiagaraParameterHandle Handle(Input.GetName());
	const FNiagaraScriptMergeManager::FApplyDiffResults Results = FNiagaraScriptMergeManager::Get()->ResetModuleInputToBase(Site.Emitter, Site.Emitter.GetEmitterData()->GetParent(),
		Site.Output->GetUsage(), Site.Output->GetUsageId(), FunctionCall.NodeGuid, Handle.GetName().ToString());
	if (!Results.bSucceeded)
	{
		return false;
	}

	// The merge rewrites the owning script's rapid iteration parameters only, so the other scripts compiled from the stack take its result.
	TArray<FNiagaraVariable> Parameters;
	OwningScript->RapidIterationParameters.GetParameters(Parameters);
	TArray<FNiagaraVariable> RemovedParameters = OriginalParameters.FilterByPredicate([&Parameters](const FNiagaraVariable& Parameter) { return !Parameters.Contains(Parameter); });
	if (!Parameters.IsEmpty() || !RemovedParameters.IsEmpty())
	{
		const auto IsStatic = [](const FNiagaraVariable& Parameter) { return Parameter.GetType().IsStatic(); };
		const bool bNeedsRecompile = Parameters.ContainsByPredicate(IsStatic) || RemovedParameters.ContainsByPredicate(IsStatic);
		TArray<TWeakObjectPtr<UNiagaraScript>> AffectedScripts;
		FNiagaraStackGraphUtilities::FindAffectedScripts(Site.System, Site.Emitter, FunctionCall, AffectedScripts);
		for (const TWeakObjectPtr<UNiagaraScript>& AffectedScript : AffectedScripts)
		{
			UNiagaraScript* Script = AffectedScript.Get();
			if (Script == nullptr)
			{
				continue;
			}
			if (Script != OwningScript)
			{
				Script->Modify();
				for (const FNiagaraVariable& Parameter : Parameters)
				{
					Script->RapidIterationParameters.SetParameterData(OwningScript->RapidIterationParameters.GetParameterData(Parameter), Parameter, true);
				}
				for (const FNiagaraVariable& Parameter : RemovedParameters)
				{
					Script->RapidIterationParameters.RemoveParameter(Parameter);
				}
			}
			UNiagaraScriptSource* Source = bNeedsRecompile ? Cast<UNiagaraScriptSource>(Script->GetLatestSource()) : nullptr;
			if (Source != nullptr && Source->NodeGraph != nullptr)
			{
				Source->NodeGraph->NotifyGraphNeedsRecompile();
			}
		}
	}

	Private::BroadcastInputValueChanged(HandleSystem, FunctionCall, Input);
	return true;
}

TOptional<FNiagaraVariableMetaData> GetInputMetaData(UNiagaraSystem& System, const FNiagaraScriptCallInputHandle& Input)
{
	const UNiagaraNodeFunctionCall* FunctionCall = Private::FindScriptCall(System, Input.GetScriptCall());
	return FunctionCall != nullptr ? Private::GetInputMetaData(*FunctionCall, Input.GetVariable()) : TOptional<FNiagaraVariableMetaData>();
}

namespace Private
{
	/** The dynamic input an override pin is linked to; null for any other source. */
	UNiagaraNodeFunctionCall* FindDynamicInputNode(const UEdGraphPin& OverridePin)
	{
		UEdGraphNode* LinkedNode = OverridePin.LinkedTo.Num() == 1 && OverridePin.LinkedTo[0] != nullptr ? OverridePin.LinkedTo[0]->GetOwningNodeUnchecked() : nullptr;
		return LinkedNode != nullptr && !LinkedNode->IsA<UNiagaraNodeCustomHlsl>() ? Cast<UNiagaraNodeFunctionCall>(LinkedNode) : nullptr;
	}

	/** The call whose input DynamicInput supplies, with that input in OutInput; null when the override it feeds belongs to no call that still reads it there. */
	UNiagaraNodeFunctionCall* FindSuppliedInput(UNiagaraNodeFunctionCall& DynamicInput, FNiagaraVariableBase& OutInput)
	{
		FPinCollectorArray OutputPins;
		DynamicInput.GetOutputPins(OutputPins);
		UEdGraphPin* OverridePin = !OutputPins.IsEmpty() && OutputPins[0] != nullptr && OutputPins[0]->LinkedTo.Num() == 1 ? OutputPins[0]->LinkedTo[0] : nullptr;
		UNiagaraNodeParameterMapSet* OverrideNode = OverridePin != nullptr ? Cast<UNiagaraNodeParameterMapSet>(OverridePin->GetOwningNodeUnchecked()) : nullptr;
		UEdGraphPin* OverrideMapOutput = OverrideNode != nullptr ? FNiagaraStackGraphUtilities::GetParameterMapOutputPin(*OverrideNode) : nullptr;
		if (OverrideMapOutput == nullptr)
		{
			return nullptr;
		}

		const FNiagaraParameterHandle AliasedHandle(OverridePin->PinName);
		const FNiagaraParameterHandle ModuleHandle = FNiagaraParameterHandle::CreateModuleParameterHandle(AliasedHandle.GetName());
		for (UEdGraphPin* LinkedPin : OverrideMapOutput->LinkedTo)
		{
			UNiagaraNodeFunctionCall* Owner = LinkedPin != nullptr ? Cast<UNiagaraNodeFunctionCall>(LinkedPin->GetOwningNodeUnchecked()) : nullptr;
			// The override node's map also flows on to later stack nodes, and sibling dynamic inputs share one override node, so only the call
			// whose name the pin is aliased with, and that reads it as its override, owns it.
			if (Owner != nullptr && FNiagaraParameterHandle::CreateAliasedModuleParameterHandle(ModuleHandle, Owner) == AliasedHandle && FNiagaraStackGraphUtilities::GetStackFunctionInputOverridePin(*Owner, AliasedHandle) == OverridePin)
			{
				const FNiagaraTypeDefinition Type = UEdGraphSchema_Niagara::PinToTypeDefinition(OverridePin);
				OutInput = FNiagaraVariableBase(Type, ModuleHandle.GetParameterHandleString());
				return Owner;
			}
		}

		return nullptr;
	}

	/** The module whose input a chain of dynamic inputs ends in, the call itself for a module; null when the chain is cut off. */
	UNiagaraNodeFunctionCall* FindOwningModule(UNiagaraNodeFunctionCall& FunctionCall)
	{
		UNiagaraNodeFunctionCall* Call = &FunctionCall;
		while (Call != nullptr && !StackAssetOperationsPrivate::IsModule(*Call))
		{
			FNiagaraVariableBase SuppliedInput;
			Call = FindSuppliedInput(*Call, SuppliedInput);
		}

		return Call;
	}
}

TOptional<FNiagaraScriptCallInputValue> GetInputValue(const UNiagaraSystem& System, const FNiagaraScriptCallInputHandle& Input)
{
	UNiagaraNodeFunctionCall* FunctionCall = Private::FindScriptCallToRead(System, Input.GetScriptCall());
	if (FunctionCall == nullptr)
	{
		return TOptional<FNiagaraScriptCallInputValue>();
	}

	TOptional<FNiagaraScriptCallInputValue> Value = Private::GetInputValue(*FunctionCall, Input.GetVariable());
	if (!Value.IsSet() || Value->Mode != ENiagaraScriptCallInputValueMode::Dynamic)
	{
		return Value;
	}

	const FNiagaraParameterHandle AliasedHandle = FNiagaraParameterHandle::CreateAliasedModuleParameterHandle(FNiagaraParameterHandle(Input.GetName()), FunctionCall);
	const UEdGraphPin* OverridePin = FNiagaraStackGraphUtilities::GetStackFunctionInputOverridePin(*FunctionCall, AliasedHandle);
	UNiagaraNodeFunctionCall* DynamicInput = OverridePin != nullptr ? Private::FindDynamicInputNode(*OverridePin) : nullptr;
	Value->DynamicInput = DynamicInput != nullptr ? Private::MakeDynamicInputHandle(System, *DynamicInput) : FNiagaraDynamicInputHandle();
	return Value;
}

FNiagaraScriptCallInputHandle GetDynamicInputTarget(const UNiagaraSystem& System, const FNiagaraDynamicInputHandle& DynamicInput)
{
	UNiagaraNodeFunctionCall* FunctionCall = Private::FindScriptCallToRead(System, DynamicInput);
	if (FunctionCall == nullptr || StackAssetOperationsPrivate::IsModule(*FunctionCall))
	{
		return FNiagaraScriptCallInputHandle();
	}

	FNiagaraVariableBase Input;
	UNiagaraNodeFunctionCall* Owner = Private::FindSuppliedInput(*FunctionCall, Input);
	Private::FInputSite Site;
	if (Owner == nullptr || !Private::FindInputSite(*Owner, Input, Site))
	{
		return FNiagaraScriptCallInputHandle();
	}

	const FNiagaraScriptCallHandle OwnerCall = Private::MakeScriptCallHandle(System, *Owner);
	return OwnerCall.IsValid() ? Private::MakeInputHandle(OwnerCall, Input) : FNiagaraScriptCallInputHandle();
}

bool SetLocalInputValue(UNiagaraSystem& System, const FNiagaraScriptCallInputHandle& Input, FConstStructView Value, bool bShouldTransact)
{
	UNiagaraNodeFunctionCall* FunctionCall = Private::FindScriptCall(System, Input.GetScriptCall());
	return FunctionCall != nullptr && Private::SetLocalInputValue(*FunctionCall, Input.GetVariable(), Value, bShouldTransact, &System);
}

bool SetObjectInputValue(UNiagaraSystem& System, const FNiagaraScriptCallInputHandle& Input, UObject* Object, bool bShouldTransact)
{
	UNiagaraNodeFunctionCall* FunctionCall = Private::FindScriptCall(System, Input.GetScriptCall());
	return FunctionCall != nullptr && Private::SetObjectInputValue(*FunctionCall, Input.GetVariable(), Object, bShouldTransact, &System);
}

bool SetDataInterfaceInputValue(UNiagaraSystem& System, const FNiagaraScriptCallInputHandle& Input, const UNiagaraDataInterface& Source, bool bShouldTransact)
{
	UNiagaraNodeFunctionCall* FunctionCall = Private::FindScriptCall(System, Input.GetScriptCall());
	return FunctionCall != nullptr && Private::SetDataInterfaceInputValue(*FunctionCall, Input.GetVariable(), Source, bShouldTransact, &System);
}

bool SetExpressionInputValue(UNiagaraSystem& System, const FNiagaraScriptCallInputHandle& Input, const FString& Expression, bool bShouldTransact)
{
	UNiagaraNodeFunctionCall* FunctionCall = Private::FindScriptCall(System, Input.GetScriptCall());
	return FunctionCall != nullptr && Private::SetExpressionInputValue(*FunctionCall, Input.GetVariable(), Expression, bShouldTransact, &System);
}

bool CanSetDynamicInputValue(UNiagaraSystem& System, const FNiagaraScriptCallInputHandle& Input, const UNiagaraScript& Script, FText& OutReason, const FGuid& Version, const FGuid& NodeId, const FString& CallName)
{
	UNiagaraNodeFunctionCall* FunctionCall = Private::FindScriptCall(System, Input.GetScriptCall());
	if (FunctionCall == nullptr)
	{
		OutReason = FText::Format(LOCTEXT("DynamicInputCallMissing", "'{0}' does not have the call the input handle names; it may have been removed."), FText::FromString(System.GetPathName()));
		return false;
	}

	return Private::CanSetDynamicInputValue(System, *FunctionCall, Input.GetVariable(), Script, Version, NodeId, CallName, OutReason);
}

FNiagaraDynamicInputHandle SetDynamicInputValue(UNiagaraSystem& System, const FNiagaraScriptCallInputHandle& Input, UNiagaraScript& Script, const FSetDynamicInputOptions& Options, bool bShouldTransact)
{
	FText Reason;
	UNiagaraNodeFunctionCall* FunctionCall = Private::FindScriptCall(System, Input.GetScriptCall());
	if (FunctionCall == nullptr || !Private::CanSetDynamicInputValue(System, *FunctionCall, Input.GetVariable(), Script, Options.Version, Options.NodeId, Options.CallName, Reason))
	{
		return FNiagaraDynamicInputHandle();
	}

	UNiagaraNodeFunctionCall* DynamicInput = Private::SetDynamicInputValue(*FunctionCall, Input.GetVariable(), Script, Options, FString(), bShouldTransact, &System);
	return DynamicInput != nullptr ? Private::MakeDynamicInputHandle(System, *DynamicInput) : FNiagaraDynamicInputHandle();
}

TArray<FNiagaraVariableBase> GetLinkableParameters(const UNiagaraSystem& System, const FNiagaraScriptCallInputHandle& Input)
{
	TRACE_CPUPROFILER_EVENT_SCOPE_ON_CHANNEL(UE::Niagara::AssetOperations::GetLinkableParameters, NiagaraChannel);

	TArray<FNiagaraVariableBase> Parameters;
	UNiagaraNodeFunctionCall* FunctionCall = Private::FindScriptCallToRead(System, Input.GetScriptCall());
	UNiagaraNodeFunctionCall* Module = FunctionCall != nullptr ? Private::FindOwningModule(*FunctionCall) : nullptr;
	Private::FInputSite Site;
	if (Module == nullptr || !Private::FindInputSite(*FunctionCall, Input.GetVariable(), Site) || Site.bStatic)
	{
		return Parameters;
	}

	const FNiagaraTypeDefinition& InputType = Input.GetVariable().GetType();
	FNiagaraStackGraphUtilities::VisitLinkableParametersForStackFunctionInput(System, *Module, [&Parameters, &InputType](const FNiagaraVariableBase& Parameter)
	{
		if (!FNiagaraEditorUtilities::AreTypesAssignable(Parameter.GetType(), InputType))
		{
			return false;
		}

		Parameters.AddUnique(Parameter);
		return true;
	});
	return Parameters;
}

bool SetLinkedInputValue(UNiagaraSystem& System, const FNiagaraScriptCallInputHandle& Input, const FNiagaraVariableBase& Parameter, bool bShouldTransact)
{
	UNiagaraNodeFunctionCall* FunctionCall = Private::FindScriptCall(System, Input.GetScriptCall());
	Private::FInputSite Site;
	if (FunctionCall == nullptr || !Private::FindInputSite(*FunctionCall, Input.GetVariable(), Site) || !StackAssetOperationsPrivate::CanInputTakeType(Parameter.GetType(), Input.GetVariable().GetType()))
	{
		return false;
	}

	return Private::SetLinkedInputValue(*FunctionCall, Input.GetVariable(), Parameter, bShouldTransact, System);
}

bool CanResetInput(UNiagaraSystem& System, const FNiagaraScriptCallInputHandle& Input)
{
	const bool bIncludeBranchesCulledBySwitch = true;
	return Private::CanResetInput(System, Input, bIncludeBranchesCulledBySwitch);
}

bool Private::CanResetInput(UNiagaraSystem& System, const FNiagaraScriptCallInputHandle& Input, bool bIncludeBranchesCulledBySwitch)
{
	UNiagaraNodeFunctionCall* FunctionCall = Private::FindScriptCall(System, Input.GetScriptCall());
	return FunctionCall != nullptr && Private::CanResetInput(*FunctionCall, Input.GetVariable(), bIncludeBranchesCulledBySwitch);
}

bool ResetInput(UNiagaraSystem& System, const FNiagaraScriptCallInputHandle& Input, bool bShouldTransact)
{
	UNiagaraNodeFunctionCall* FunctionCall = Private::FindScriptCall(System, Input.GetScriptCall());
	return FunctionCall != nullptr && Private::ResetInput(*FunctionCall, Input.GetVariable(), bShouldTransact, &System);
}

bool CanResetInputToBase(UNiagaraSystem& System, const FNiagaraScriptCallInputHandle& Input)
{
	UNiagaraNodeFunctionCall* FunctionCall = Private::FindScriptCall(System, Input.GetScriptCall());
	return FunctionCall != nullptr && Private::CanResetInputToBase(*FunctionCall, Input.GetVariable());
}

bool ResetInputToBase(UNiagaraSystem& System, const FNiagaraScriptCallInputHandle& Input, bool bShouldTransact)
{
	UNiagaraNodeFunctionCall* FunctionCall = Private::FindScriptCall(System, Input.GetScriptCall());
	return FunctionCall != nullptr && Private::ResetInputToBase(*FunctionCall, Input.GetVariable(), bShouldTransact, &System);
}

namespace Private
{
	void ApplyInputDefault(UNiagaraNodeFunctionCall& FunctionCall, const FNiagaraVariableBase& Input, const FInputSite& Site, const FNiagaraScriptCallInputValue& Default)
	{
		const bool bHasOverride = FNiagaraStackGraphUtilities::GetStackFunctionInputOverridePin(FunctionCall, Site.AliasedHandle) != nullptr;
		if (Default.Mode == ENiagaraScriptCallInputValueMode::Object && !bHasOverride)
		{
			// An object input is edited through its override's input node, so it needs one from the start.
			SetObjectOverride(FunctionCall, Input, Site, Default.Object);
			return;
		}

		const UNiagaraDataInterface* ClassDefault = Default.Mode == ENiagaraScriptCallInputValueMode::DataInterface ? Cast<UNiagaraDataInterface>(Input.GetType().GetClass()->GetDefaultObject()) : nullptr;
		if (ClassDefault != nullptr && Default.DataInterface != nullptr && !bHasOverride && !Default.DataInterface->Equals(ClassDefault))
		{
			// A default the script authored is copied to the call, so editing the call's never reaches the script's own.
			SetDataInterfaceOverride(FunctionCall, Input, Site, *Default.DataInterface);
			return;
		}

		ResetInput(FunctionCall, Input, Site, Default, false, nullptr);
	}

	void ApplyInputDefault(UNiagaraNodeFunctionCall& FunctionCall, const FNiagaraVariableBase& Input)
	{
		FInputSite Site;
		if (FindInputSite(FunctionCall, Input, Site))
		{
			ApplyInputDefault(FunctionCall, Input, Site, ReadInputDefault(FunctionCall, Input, Site));
		}
	}

	/** The inputs the called script declares, its static switches included. Without bIncludeInputsCulledBySwitch the inputs its static switches currently cull are left out. */
	TArray<FNiagaraVariable> ListInputs(UNiagaraNodeFunctionCall& FunctionCall, bool bIncludeInputsCulledBySwitch = true)
	{
		TArray<FNiagaraVariable> Inputs;
		FInputSite Site;
		if (!FindCallSite(FunctionCall, Site))
		{
			return Inputs;
		}

		FCompileConstantResolver ConstantResolver = Site.MakeConstantResolver();
		TSet<FNiagaraVariable> CulledInputs;
		FNiagaraStackGraphUtilities::GetStackFunctionInputs(FunctionCall, Inputs, CulledInputs, ConstantResolver, FNiagaraStackGraphUtilities::ENiagaraGetStackFunctionInputPinsOptions::ModuleInputsOnly);
		if (!bIncludeInputsCulledBySwitch)
		{
			Inputs.RemoveAll([&CulledInputs](const FNiagaraVariable& Input)
			{
				return CulledInputs.Contains(Input);
			});
		}

		TArray<UEdGraphPin*> SwitchPins;
		TSet<UEdGraphPin*> CulledSwitchPins;
		FNiagaraStackGraphUtilities::GetStackFunctionStaticSwitchPins(FunctionCall, SwitchPins, CulledSwitchPins, ConstantResolver);
		for (const UEdGraphPin* SwitchPin : SwitchPins)
		{
			Inputs.AddUnique(UEdGraphSchema_Niagara::PinToNiagaraVariable(SwitchPin));
		}

		Inputs.RemoveAll([](const FNiagaraVariable& Input)
		{
			return !Input.GetType().IsValid();
		});
		return Inputs;
	}

	/**
	 * Calls Visit with the site and default of each of a call's inputs that has a site. The static switches go first, one at a time, since the
	 * branch they select decides the others' defaults; the others' defaults then come from one walk of the called script.
	 */
	void ForEachInputDefault(UNiagaraNodeFunctionCall& FunctionCall, TConstArrayView<FNiagaraVariableBase> Inputs, TFunctionRef<void(const FNiagaraVariableBase&, const FInputSite&, const FNiagaraScriptCallInputValue&)> Visit)
	{
		FInputSite CallSite;
		if (!FindCallSite(FunctionCall, CallSite))
		{
			return;
		}

		TArray<FNiagaraVariableBase> ValueInputs;
		for (const FNiagaraVariableBase& Input : Inputs)
		{
			FInputSite Site;
			if (!CallSite.CalledGraph->IsStaticSwitch(Input).Get(false))
			{
				ValueInputs.Add(Input);
			}
			else if (FindInputSite(FunctionCall, Input, Site))
			{
				Visit(Input, Site, ReadInputDefault(FunctionCall, Input, Site));
			}
		}

		if (ValueInputs.IsEmpty())
		{
			return;
		}

		const FCompileConstantResolver ConstantResolver = CallSite.MakeConstantResolver();
		TArray<FNiagaraVariable> ModuleInputs;
		FNiagaraStackGraphUtilities::GetStackFunctionInputs(FunctionCall, ModuleInputs, ConstantResolver, FNiagaraStackGraphUtilities::ENiagaraGetStackFunctionInputPinsOptions::ModuleInputsOnly);
		TArray<FInputSite> Sites;
		TArray<FName> PinNames;
		TArray<int32> PinIndices;
		for (const FNiagaraVariableBase& Input : ValueInputs)
		{
			FInputSite& Site = Sites.Add_GetRef(CallSite);
			const bool bModuleInput = ModuleInputs.ContainsByPredicate([&Input](const FNiagaraVariable& ModuleInput)
			{
				return ModuleInput.GetName() == Input.GetName() && ModuleInput.GetType() == Input.GetType();
			});
			if (!bModuleInput)
			{
				Site.CalledGraph = nullptr;
				PinIndices.Add(INDEX_NONE);
				continue;
			}

			Site.AliasedHandle = FNiagaraParameterHandle::CreateAliasedModuleParameterHandle(FNiagaraParameterHandle(Input.GetName()), &FunctionCall);
			PinIndices.Add(HasDefaultPin(Input, Site) ? PinNames.Add(Input.GetName()) : INDEX_NONE);
		}

		TArray<UEdGraphPin*> DefaultPins;
		DefaultPins.SetNumZeroed(PinNames.Num());
		if (!PinNames.IsEmpty())
		{
			const bool bIncludeBranchesCulledBySwitch = true;
			FunctionCall.FindParameterMapDefaultValuePins(PinNames, CallSite.Output->GetUsage(), ConstantResolver, DefaultPins, bIncludeBranchesCulledBySwitch);
		}
		for (int32 Index = 0; Index < ValueInputs.Num(); ++Index)
		{
			const FInputSite& Site = Sites[Index];
			if (Site.CalledGraph != nullptr)
			{
				const FNiagaraVariableBase& Input = ValueInputs[Index];
				Visit(Input, Site, PinIndices[Index] != INDEX_NONE ? ReadPinDefault(Input.GetType(), DefaultPins[PinIndices[Index]]) : ReadInputDefault(FunctionCall, Input, Site));
			}
		}
	}

	void ApplyInputDefaults(UNiagaraNodeFunctionCall& FunctionCall, bool bIncludeInputsCulledBySwitch)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE_ON_CHANNEL(UE::Niagara::AssetOperations::ApplyInputDefaults, NiagaraChannel);

		TArray<FNiagaraVariableBase> Inputs;
		for (const FNiagaraVariable& Input : ListInputs(FunctionCall, bIncludeInputsCulledBySwitch))
		{
			Inputs.Add(Input);
		}

		ForEachInputDefault(FunctionCall, Inputs, [&FunctionCall](const FNiagaraVariableBase& Input, const FInputSite& Site, const FNiagaraScriptCallInputValue& Default)
		{
			ApplyInputDefault(FunctionCall, Input, Site, Default);
		});
	}
}

TArray<FNiagaraScriptCallInputHandle> GetInputs(UNiagaraSystem& System, const FNiagaraScriptCallHandle& ScriptCall)
{
	TArray<FNiagaraScriptCallInputHandle> Inputs;
	if (UNiagaraNodeFunctionCall* FunctionCall = Private::FindScriptCall(System, ScriptCall))
	{
		for (const FNiagaraVariable& Input : Private::ListInputs(*FunctionCall))
		{
			Inputs.Add(Private::MakeInputHandle(ScriptCall, Input));
		}
	}

	return Inputs;
}

bool ResetInputs(UNiagaraSystem& System, TConstArrayView<FNiagaraScriptCallInputHandle> Inputs, bool bShouldTransact)
{
	TRACE_CPUPROFILER_EVENT_SCOPE_ON_CHANNEL(UE::Niagara::AssetOperations::ResetInputs, NiagaraChannel);

	TArray<TPair<FNiagaraScriptCallHandle, TArray<FNiagaraVariableBase>>> Calls;
	for (const FNiagaraScriptCallInputHandle& Input : Inputs)
	{
		TPair<FNiagaraScriptCallHandle, TArray<FNiagaraVariableBase>>* Call = Calls.FindByPredicate([&Input](const TPair<FNiagaraScriptCallHandle, TArray<FNiagaraVariableBase>>& Candidate)
		{
			return Candidate.Key == Input.GetScriptCall();
		});
		if (Call == nullptr)
		{
			Call = &Calls.Emplace_GetRef(Input.GetScriptCall(), TArray<FNiagaraVariableBase>());
		}
		Call->Value.Add(Input.GetVariable());
	}

	const FScopedTransaction Transaction(NSLOCTEXT("Niagara", "ResetInputsToDefault", "Reset inputs to default"), bShouldTransact && !Calls.IsEmpty());
	bool bChanged = false;
	for (const TPair<FNiagaraScriptCallHandle, TArray<FNiagaraVariableBase>>& Call : Calls)
	{
		if (UNiagaraNodeFunctionCall* FunctionCall = Private::FindScriptCall(System, Call.Key))
		{
			Private::ForEachInputDefault(*FunctionCall, Call.Value, [&System, FunctionCall, &bChanged](const FNiagaraVariableBase& Input, const Private::FInputSite& Site, const FNiagaraScriptCallInputValue& Default)
			{
				bChanged |= Private::ResetInput(*FunctionCall, Input, Site, Default, false, &System);
			});
		}
	}

	return bChanged;
}

}

#undef LOCTEXT_NAMESPACE
