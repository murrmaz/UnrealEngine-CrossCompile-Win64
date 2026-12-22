// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_EDITOR

#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialExterns.h"
#include "Containers/StaticArray.h"
#include "Materials/Translation/MaterialFrontend.h"
#include "Materials/Translation/MaterialGraph.h"
#include "Materials/Translation/MaterialModuleData.h"
#include "Materials/Translation/MaterialTranslationQueries.h"
#include "Materials/Translation/MaterialUniforms.h"
#include "Algo/AnyOf.h"
#include "Algo/Count.h"
#include "Algo/Find.h"
#include "Materials/MaterialAggregate.h"
#include "Materials/MaterialAttributesAggregate.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialFunctionInterface.h"
#include "Materials/Translation/MaterialSubstrateTranslation.h"
#include "Materials/Translation/MaterialTextureKindTranslation.h"
#include "MaterialExpressionIO.h"
#include "MIR/MIRModule.h"
#include "MIR/MIRValues.h"
#include "MIR/MIRExtern.h"
#include "Materials/IMaterialBuildEngineHost.h"
#include "Materials/Material.h"
#include "Materials/MaterialEditorBuildData.h"
#include "Materials/MaterialInterface.h"
#include "Materials/MaterialExpressionReroute.h"
#include "Materials/MaterialExpressionNamedReroute.h"
#include "ColorManagement/ColorSpace.h"
#include "Engine/Font.h"
#include "Materials/MaterialParameterCollection.h"
#include "Materials/MaterialShaderMapKey.h"
#include "Materials/MaterialExternalCodeRegistry.h"
#include "Materials/MaterialStaticSwitchBranchOverrideRegistry.h"
#include "Materials/MaterialExpressionUtils.h"
#include "Engine/Texture.h"
#include "Engine/TextureCollection.h"
#include "Curves/CurveLinearColorAtlas.h"
#include "RenderUtils.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "Shader/Preshader2.h"
#include "SparseVolumeTexture/SparseVolumeTexture.h"
#include "VT/RuntimeVirtualTexture.h"
#include "MaterialShared.h"
#include "SparseVolumeTexture/SparseVolumeTexture.h"
#include "StaticParameterSet.h"

/*------------------------------------------------------------------------------------------------------------------*/
/*                                                  FMaterialEmitter                                                */
/*------------------------------------------------------------------------------------------------------------------*/

FMaterialEmitter::FMaterialEmitter(MIR::FModule& InModule, MIR::IFrontend& InFrontend)
	: MIR::FEmitter({ .Module = &InModule, .Frontend = &InFrontend })
{
}

FMaterialEmitter::~FMaterialEmitter() = default;

/*---------------------------------- Material outputs ------------------------------*/

// Module user data tracking which material output each root output implements, and the custom outputs.
struct FMaterialOutputsData
{
	TMap<const MIR::FInstruction*, FMaterialOutputInfo> Infos;
	TArray<FMaterialCustomOutputGroup> CustomOutputGroups;
	TArray<FMaterialCustomOutput> CustomOutputs;
};

// Material properties whose output is evaluated ahead of all the others.
// The material template performs side effects between the two evaluation slots (the Parameters.WorldNormal write and
// the Substrate tree reset) that later attributes read back through externs such as PixelNormalWS.
static bool IsMaterialPropertyEvaluatedFirst(EMaterialProperty Property)
{
	return Property == MP_Normal;
}

static bool IsVertexStageMaterialProperty(EMaterialProperty Property)
{
	return Property == MP_WorldPositionOffset
		|| (Property >= MP_CustomizedUVs0 && Property <= MP_LastCustomizedUVs);
}

// Emits a root output implementing a material output for the given stage, added to the given entry point, which
// defaults to the one evaluating the stage material attributes.
static MIR::FRootOutput* EmitMaterialRootOutput(FMaterialEmitter& Em, FStringView Name, EMaterialProperty Property, EMaterialOutputFrequency Frequency, MIR::FValueRef Arg, MIR::EStage Stage, int32 EntryPointIndex = INDEX_NONE)
{
	if (Arg.IsValid())
	{
		Arg = Arg.To(Arg->GetStageValue(Stage));
	}

	MaterialTranslation::RequestMaterialPropertyPrecision(Arg, Property);

	const int32 Priority = IsMaterialPropertyEvaluatedFirst(Property) ? 0 	// Normal goes first
		: Property == MP_CustomOutput ? 2 								// Custom outputs go last
		: 1; 															// All other attributes (BaseColor, Emissive, etc)

	const int32 OutputEntryPointIndex = EntryPointIndex != INDEX_NONE ? EntryPointIndex : FMaterialModuleData::Get(Em.GetModule()).EntryPoints.GetStageEntryPoint(Stage);
	// A CustomizedUV is only needed when a later stage reads the texture coordinate, which marks it live, see the TexCoord extern.
	const bool bIsCustomizedUV = Property >= MP_CustomizedUVs0 && Property <= MP_LastCustomizedUVs;
	MIR::FRootOutput* Output = Em.RootOutput(OutputEntryPointIndex, Name, Arg, Priority, bIsCustomizedUV ? MIR::ERootOutputLiveness::StartsDead : MIR::ERootOutputLiveness::StartsLive);
	if (bIsCustomizedUV)
	{
		FMaterialModuleData::Get(Em.GetModule()).CustomizedUVOutputs[Property - MP_CustomizedUVs0] = Output;
	}
	Em.ModuleUserData().GetOrSetNew<FMaterialOutputsData>().Infos.Add(Output, { Property, Frequency });
	return Output;
}

// Vertex-frequency outputs emit one root output for the vertex stage. Pixel-frequency outputs emit one root output for
// the pixel stage and one for the compute stage, each with its own stage-pure value. Unused slots in the returned array
// are left as nullptr.
static TStaticArray<MIR::FRootOutput*, 2> EmitMaterialRootOutputs(FMaterialEmitter& Em, FStringView Name, EMaterialProperty Property, EMaterialOutputFrequency Frequency, MIR::FValueRef Arg)
{
	// Material attributes is not a real material attribute, the translator should never create an output for this property.
	check(Property != MP_MaterialAttributes);
	TStaticArray<MIR::FRootOutput*, 2> Outputs{ InPlace, nullptr };
	if (Frequency == EMaterialOutputFrequency::PerVertex)
	{
		const int32 EntryPointIndex = Property == MP_WorldPositionOffset ? FMaterialModuleData::Get(Em.GetModule()).EntryPoints.WorldPositionOffset : INDEX_NONE;
		Outputs[0] = EmitMaterialRootOutput(Em, Name, Property, Frequency, Arg, MIR::Stage_Vertex, EntryPointIndex);
		return Outputs;
	}
	Outputs[0] = EmitMaterialRootOutput(Em, Name, Property, Frequency, Arg, MIR::Stage_Pixel);
	Outputs[1] = EmitMaterialRootOutput(Em, Name, Property, Frequency, Arg, MIR::Stage_Compute);
	return Outputs;
}

MIR::FValue* FMaterialEmitter::SetMaterialOutput(EMaterialProperty Property, MIR::FValueRef Arg)
{
	checkf(Property != MP_CustomOutput, TEXT("This API does not support CustomOutputs, use SetCustomOutputs() instead."));

	const FString Name = MaterialAttributesAggregate::GetAttribute(Property)->Name.ToString();
	const EMaterialOutputFrequency Frequency = IsVertexStageMaterialProperty(Property) ? EMaterialOutputFrequency::PerVertex : EMaterialOutputFrequency::PerPixel;

	TStaticArray<MIR::FRootOutput*, 2> Outputs = EmitMaterialRootOutputs(*this, Name, Property, Frequency, Arg);

	// Return a representative stage specific output.
	return Outputs[0]->Arg;
}

void FMaterialEmitter::SetCustomOutputs(FStringView Name, TConstArrayView<MIR::FValueRef> Args, EMaterialOutputFrequency Frequency)
{
	SetCustomOutputs(Name, Args, Frequency, TConstArrayView<bool>{});
}

void FMaterialEmitter::SetCustomOutputs(FStringView Name, TConstArrayView<MIR::FValueRef> Args, EMaterialOutputFrequency Frequency, TConstArrayView<bool> DedicatedEntryPointFlags)
{
	EmitCustomOutputs(Name, Args, Frequency, DedicatedEntryPointFlags, EMaterialCustomOutputEvaluation::Shared);
}

void FMaterialEmitter::SetCustomOutputs(FStringView Name, TConstArrayView<MIR::FValueRef> Args, EMaterialOutputFrequency Frequency, EMaterialCustomOutputEvaluation Evaluation)
{
	EmitCustomOutputs(Name, Args, Frequency, TConstArrayView<bool>{}, Evaluation);
}

void FMaterialEmitter::EmitCustomOutputs(FStringView Name, TConstArrayView<MIR::FValueRef> Args, EMaterialOutputFrequency Frequency, TConstArrayView<bool> DedicatedEntryPointFlags, EMaterialCustomOutputEvaluation Evaluation)
{
	FMaterialOutputsData& OutputsData = ModuleUserData().GetOrSetNew<FMaterialOutputsData>();

	// Structural errors: nothing gets registered, so there is no value to carry a deferred
	// analysis error. Report immediately in every profile (the legacy translator always
	// compiled custom outputs, so this matches its behavior).
	auto ReportStructuralError = [this](FString&& Message)
	{
		GetFrontend()->ReportError(Message, nullptr, MAX_uint32);
		State = EState::Error;
	};

	// If this is a custom output, check that its name is unique.
	for (const FMaterialCustomOutputGroup& Group : OutputsData.CustomOutputGroups)
	{
		if (Group.Name == Name)
		{
			ReportStructuralError(FString::Printf(TEXT("A custom output with name '%.*s' already exists."), Name.Len(), Name.GetData()));
			return;
		}
	}

	// Vertex attribute evaluation also produces the previous-frame values, which a dedicated entry point would lose.
	const bool bDedicatedEntryPoint = Evaluation == EMaterialCustomOutputEvaluation::DedicatedEntryPoint;
	if ((bDedicatedEntryPoint || Algo::Find(DedicatedEntryPointFlags, true)) && Frequency != EMaterialOutputFrequency::PerPixel)
	{
		ReportStructuralError(FString::Printf(TEXT("Custom output '%.*s' can only use a dedicated entry point when evaluated per-pixel."), Name.Len(), Name.GetData()));
		return;
	}

	// FInvalid cannot be retained as a meaningful custom-output slot.
	if (IsInvalid() || Algo::AnyOf(Args, &MIR::FValueRef::IsInvalid))
	{
		return;
	}

	// Custom outputs are declared with the type of their value, and tuples have no type in the generated code.
	for (int32 i = 0; i < Args.Num(); ++i)
	{
		if (Args[i] && Args[i]->Type.AsTuple())
		{
			ReportStructuralError(FString::Printf(TEXT("Custom output '%.*s%d' cannot be a tuple."), Name.Len(), Name.GetData(), i));
			return;
		}
	}

	const int32 NumEmitted = static_cast<int32>(Algo::CountIf(Args, &MIR::FValueRef::IsValid));
	if (NumEmitted == 0)
	{
		return;
	}

	// Declare a new custom output group to include all generated individual outputs.
	const FStringView GroupName = Module->InternString(Name);
	const int32 EntryPointIndex = bDedicatedEntryPoint ? Module->AddEntryPoint(GroupName, MIR::Stage_Pixel, NumEmitted) : INDEX_NONE;
	OutputsData.CustomOutputGroups.Push(FMaterialCustomOutputGroup{ GroupName, Args.Num(), NumEmitted, OutputsData.CustomOutputs.Num(), EntryPointIndex });

	// Allocate a small buffer to make room for the custom output name plus index
	MIR::TTemporaryArray<TCHAR> TempNameBuffer{ Name.Len() + 8 };

	// Copy the custom output base name to the temp buffer.
	FCString::Snprintf(TempNameBuffer.GetData(), TempNameBuffer.Num(), TEXT("%.*s"), Name.Len(), Name.GetData());

	// Iterate over all the arguments and create the root outputs for each
	for (int32 i = 0; i < Args.Num(); ++i)
	{
		// Null arg means the caller wants slot i skipped.
		if (!Args[i])
		{
			continue;
		}

		// Append the index to the base name to make this custom output name, e.g. "TangentOutput0"
		int32 NameLen = Name.Len() + FCString::Snprintf(TempNameBuffer.GetData() + Name.Len(), TempNameBuffer.Num() - Name.Len(), TEXT("%d"), i);
		FStringView OutputName{ TempNameBuffer.GetData(), NameLen };

		// A dedicated entry point only needs the pixel stage output, since the getters run the pixel code.
		if (bDedicatedEntryPoint)
		{
			MIR::FRootOutput* Output = EmitMaterialRootOutput(*this, OutputName, MP_CustomOutput, Frequency, Args[i], MIR::Stage_Pixel, EntryPointIndex);
			OutputsData.CustomOutputs.Push({ Output->Name, Args[i]->Type, Frequency, INDEX_NONE, i, Output });
			continue;
		}

		// An output with its own entry point is evaluated only there, by its getter.
		if (DedicatedEntryPointFlags.IsValidIndex(i) && DedicatedEntryPointFlags[i])
		{
			const int32 OutputEntryPointIndex = Module->AddEntryPoint(OutputName, MIR::Stage_Pixel, 1);
			MIR::FRootOutput* Output = EmitMaterialRootOutput(*this, OutputName, MP_CustomOutput, Frequency, Args[i], MIR::Stage_Pixel, OutputEntryPointIndex);
			OutputsData.CustomOutputs.Push({ Output->Name, Args[i]->Type, Frequency, OutputEntryPointIndex, i, Output });
			continue;
		}

		TStaticArray<MIR::FRootOutput*, 2> Outputs = EmitMaterialRootOutputs(*this, OutputName, MP_CustomOutput, Frequency, Args[i]);

		// Declare the custom output descriptor.
		OutputsData.CustomOutputs.Push({ Outputs[0]->Name, Args[i]->Type, Frequency, INDEX_NONE, i, Outputs[0] });
	}
}

void FMaterialEmitter::Initialize(const FMaterialModuleParams& Params, MIR::FUserData& UserData)
{
	check(Params.MaterialInterface);
	ModuleParams = &Params;

	// The settings the externs and the HLSL generation read through the module.
	FMaterialModuleData& ModuleData = FMaterialModuleData::Get(GetModule());
	ModuleData.MaterialInterface = Params.MaterialInterface;
	ModuleData.ShaderPlatform = Params.ShaderPlatform;
	ModuleData.FeatureLevel = Params.FeatureLevel;
	ModuleData.BlendMode = Params.BlendMode;
	ModuleData.MaterialDomain = Params.MaterialDomain;
	ModuleData.bCompatibilityMode = Params.bCompatibilityMode;

	DeclareMaterialAttributesAggregate();

	// Declare the material entry points, see FMaterialEntryPoints.
	const int32 NumProperties = MaterialAttributesAggregate::GetMaterialProperties().Num();
	ModuleData.EntryPoints = {
		.VertexStage = GetModule().AddEntryPoint(TEXTVIEW("VertexStage"), MIR::Stage_Vertex, 1),
		.PixelStage = GetModule().AddEntryPoint(TEXTVIEW("PixelStage"), MIR::Stage_Pixel, NumProperties),
		.ComputeStage = GetModule().AddEntryPoint(TEXTVIEW("ComputeStage"), MIR::Stage_Compute, NumProperties),
		.WorldPositionOffset = GetModule().AddEntryPoint(TEXTVIEW("WorldPositionOffset"), MIR::Stage_Vertex, 1),
		.VertexInterpolators = GetModule().AddEntryPoint(TEXTVIEW("VertexInterpolators"), MIR::Stage_Vertex),
	};

	bCompatibilityMode = Params.bCompatibilityMode;
	VertexInterpolatorsEntryPointIndex = ModuleData.EntryPoints.VertexInterpolators;
	MaterialInterface = Params.MaterialInterface;
	BaseMaterial = Params.MaterialInterface->GetBaseMaterial();
	BuildUserDataPtr = &UserData;
}

void FMaterialEmitter::SetGraph(FMaterialGraph* InGraph)
{
	Graph = InGraph;
}

/*-------------------------------- Input management --------------------------------*/

const UMaterialExpression* FMaterialEmitter::GetCurrentExpression() const
{
	return Graph->Current.Expression;
}

MIR::FValueRef FMaterialEmitter::ErrorAt(MIR::FValueRef Node, FStringView Message)
{
	FMaterialFrontend& MaterialFrontend = *Graph->Frontend;
	const FMaterialValueSource* const Current = MaterialFrontend.GetCurrentSource();
	if (const FMaterialValueSource* Source = Node ? MaterialFrontend.FindSource(Node) : nullptr)
	{
		MaterialFrontend.SetCurrentSource(Source);
	}
	const MIR::FValueRef Result = Error(Message);
	MaterialFrontend.SetCurrentSource(Current);
	return Result;
}

uint64 FMaterialEmitter::GetVariant() const
{
	return Graph->Current.Variant;
}

int32 FMaterialEmitter::GetRequestedOutput() const
{
	return Graph->Current.RequestedOutput;
}

MIR::FValueRef FMaterialEmitter::TryInput(const FExpressionInput* InInput)
{
	return TryInput(InInput, GetVariant());
}

MIR::FValueRef FMaterialEmitter::TryInput(const FExpressionInput* InInput, uint64 InVariant)
{
	return ResolveRequestedInput(InInput, Graph->RequestInputValue(InInput, InVariant), true);
}

MIR::FValueRef FMaterialEmitter::TryAttributePinInput(const FExpressionInput* InInput, int32 AttributeIndex)
{
	return ResolveRequestedInput(InInput, Graph->RequestInputValue(InInput, 0, IsCompatibilityMode() ? AttributeIndex : INDEX_NONE), true);
}

MIR::FValueRef FMaterialEmitter::TryWholeInput(const FExpressionInput* InInput)
{
	return ResolveRequestedInput(InInput, Graph->RequestInputValue(InInput, GetVariant(), INDEX_NONE, /*bWhole*/ true), true);
}

MIR::FValueRef FMaterialEmitter::ResolveRequestedInput(const FExpressionInput* InInput, TOptional<MIR::FValue*> Result, bool bPassthrough)
{
	if (!Result.IsSet())
	{
		check(Graph->bCurrentRequestsInputsOnDemand);
		State = EState::Pending;
		return { GetInvalid(), InInput };
	}
	MIR::FValueRef Ref { Result.GetValue(), InInput };
	if (Ref.IsInvalid())
	{
		// We read FInvalid, meaning some upstream dependency errored. Turning on the error state
		// will give the option to the caller to early out, as well as signal the builder to propagate the
		// error state to current expression's outputs.
		State = EState::Error;
	}
	else
	{
		Ref.bPassthrough = bPassthrough;
	}
	return Ref;
}

bool FMaterialEmitter::IsValueMissing(const FExpressionInput* InInput, MIR::FValueRef Value) const
{
	return !Value && IsCompatibilityMode() && IsInputConnected(InInput);
}

// Compatibility mode: like legacy, only a disconnected input takes the default.
static bool UseInputDefault(const FMaterialEmitter& Em, const FExpressionInput* Input, MIR::FValueRef Value)
{
	return !Value && !Em.IsValueMissing(Input, Value);
}

MIR::FValueRef FMaterialEmitter::Input(const FExpressionInput* InInput)
{
	return Input(InInput, GetVariant());
}

MIR::FValueRef FMaterialEmitter::Input(const FExpressionInput* InInput, uint64 InVariant)
{
	MIR::FValueRef Value = TryInput(InInput, InVariant);
	if (UseInputDefault(*this, InInput, Value))
	{
		return Value.To(Errorf(TEXT("Missing '%s' input value."), *MaterialTranslation::Private::SlowFindInputName(Graph->Current.Expression, InInput).ToString()));
	}
	return Value;
}

bool FMaterialEmitter::IsInputConnected(const FExpressionInput* InInput) const
{
	return InInput && InInput->GetTracedInput().Expression;
}

MIR::FValueRef FMaterialEmitter::InputDefaultBool(const FExpressionInput* InInput, bool Default)
{
	MIR::FValueRef Value = TryInput(InInput);
	return UseInputDefault(*this, InInput, Value) ? Value.To(ConstantBool(Default)) : Value;
}

MIR::FValueRef FMaterialEmitter::InputDefaultInt(const FExpressionInput* InInput, MIR::TInteger Default)
{
	MIR::FValueRef Value = TryInput(InInput);
	return UseInputDefault(*this, InInput, Value) ? Value.To(ConstantInt(Default)) : Value;
}

MIR::FValueRef FMaterialEmitter::InputDefaultInt2(const FExpressionInput* InInput, UE::Math::TIntVector2<MIR::TInteger> Default)
{
	MIR::FValueRef Value = TryInput(InInput);
	return UseInputDefault(*this, InInput, Value) ? Value.To(ConstantInt2(Default)) : Value;
}

MIR::FValueRef FMaterialEmitter::InputDefaultInt3(const FExpressionInput* InInput, UE::Math::TIntVector3<MIR::TInteger> Default)
{
	MIR::FValueRef Value = TryInput(InInput);
	return UseInputDefault(*this, InInput, Value) ? Value.To(ConstantInt3(Default)) : Value;
}

MIR::FValueRef FMaterialEmitter::InputDefaultInt4(const FExpressionInput* InInput, UE::Math::TIntVector4<MIR::TInteger> Default)
{
	MIR::FValueRef Value = TryInput(InInput);
	return UseInputDefault(*this, InInput, Value) ? Value.To(ConstantInt4(Default)) : Value;
}

MIR::FValueRef FMaterialEmitter::InputDefaultFloat(const FExpressionInput* InInput, MIR::TFloat Default)
{
	MIR::FValueRef Value = TryInput(InInput);
	return UseInputDefault(*this, InInput, Value) ? Value.To(ConstantFloat(Default)) : Value;
}

MIR::FValueRef FMaterialEmitter::InputDefaultFloat2(const FExpressionInput* InInput, UE::Math::TVector2<MIR::TFloat> Default)
{
	MIR::FValueRef Value = TryInput(InInput);
	return UseInputDefault(*this, InInput, Value) ? Value.To(ConstantFloat2(Default)) : Value;
}

MIR::FValueRef FMaterialEmitter::InputDefaultFloat3(const FExpressionInput* InInput, UE::Math::TVector<MIR::TFloat> Default)
{
	MIR::FValueRef Value = TryInput(InInput);
	return UseInputDefault(*this, InInput, Value) ? Value.To(ConstantFloat3(Default)) : Value;
}

MIR::FValueRef FMaterialEmitter::InputDefaultFloat4(const FExpressionInput* InInput, UE::Math::TVector4<MIR::TFloat> Default)
{
	MIR::FValueRef Value = TryInput(InInput);
	return UseInputDefault(*this, InInput, Value) ? Value.To(ConstantFloat4(Default)) : Value;
}

MIR::FValueRef FMaterialEmitter::InputDefault(const FExpressionInput* InInput, MIR::FValueRef Default)
{
	MIR::FValueRef Value = TryInput(InInput);
	return UseInputDefault(*this, InInput, Value) ? Default : Value;
}

/*-------------------------------- Output management -------------------------------*/

FMaterialEmitter& FMaterialEmitter::Output(int32 OutputIndex, MIR::FValueRef Value)
{
	// Translator-synthesized emissions (e.g. the hidden legacy-to-Substrate root conversion)
	// call Output() with no current source expression.
	// There is no precision setting to read and no FExpressionOutput to bind against in that case.
	UMaterialExpression* Expression = Graph->Current.Expression;
	if (Value.IsValid() && Expression != nullptr)
	{
		// The precision setting of the expression applies to every output it defines.
		const MIR::EPrecisionFlags PrecisionMarkup = MaterialTranslation::GetPrecisionFlags(Expression->Precision);
		Value = ApplyPrecisionMarkup(Value, PrecisionMarkup);

		Output(Expression->GetOutput(OutputIndex), Value);
	}
	return *this;
}

static MIR::FSwizzleMask GetSwizzleMaskFromExpressionOutputMask(const FExpressionOutput& ExpressionOutput)
{
	MIR::FSwizzleMask SwizzleMask;
	if (ExpressionOutput.MaskR)
	{
		SwizzleMask.Append(MIR::EVectorComponent::X);
	}
	if (ExpressionOutput.MaskG)
	{
		SwizzleMask.Append(MIR::EVectorComponent::Y);
	}
	if (ExpressionOutput.MaskB)
	{
		SwizzleMask.Append(MIR::EVectorComponent::Z);
	}
	if (ExpressionOutput.MaskA)
	{
		SwizzleMask.Append(MIR::EVectorComponent::W);
	}
	return SwizzleMask;
}

FMaterialEmitter& FMaterialEmitter::Output(const FExpressionOutput* ExpressionOutput, MIR::FValueRef Value)
{
	if (Value.IsValid())
	{
		Graph->BindOutput(ExpressionOutput, Value);
	}
	return *this;
}

FMaterialEmitter& FMaterialEmitter::OutputUnset(MIR::FValueRef Value)
{
	if (Value && State != EState::Pending)
	{
		Graph->BindUnboundOutputs(Value);
	}
	return *this;
}

FMaterialEmitter& FMaterialEmitter::OutputsWithComponentMask(MIR::FValueRef Value)
{
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	SetPreMaskOutputValue(Value);
	PRAGMA_ENABLE_DEPRECATION_WARNINGS

	for (const FExpressionOutput& ExpressionOutput : Graph->Current.Expression->GetOutputs())
	{
		// Get the swizzle mask from this expression output component mask
		MIR::FSwizzleMask SwizzleMask = GetSwizzleMaskFromExpressionOutputMask(ExpressionOutput);

		// Apply the output's swizzle mask to the value
		MIR::FValueRef OutputValue = SwizzleMask.NumComponents > 0 ? Swizzle(Value, SwizzleMask) : Value;

		// Bind the resulting value to the output
		Output(&ExpressionOutput, OutputValue);
	}
	return *this;
}

FMaterialEmitter& FMaterialEmitter::SetPreMaskOutputValue(MIR::FValueRef Value)
{
	if (Value.IsValid())
	{
		Graph->BindPreMaskOutputs(Value);
	}
	return *this;
}

/*------------------------------- Subgraph management ------------------------------*/

void FMaterialEmitter::Subgraph(FName Name, int32 NumInputs, TArrayView<FMaterialSubgraphOutputMapping> Outputs)
{
	Graph->DeclareSubgraph(Name, NumInputs, Outputs);
}

void FMaterialEmitter::Subgraph(FName Name, int32 NumInputs, TArrayView<FMaterialSubgraphOutputMapping> Outputs, FMaterialParameterInfo const& ParameterOwner)
{
	Graph->DeclareSubgraph(Name, NumInputs, Outputs, ParameterOwner);
}

void FMaterialEmitter::Subgraph(FName Name, int32 NumInputs, TArrayView<FMaterialSubgraphOutputMapping> Outputs, FMaterialParameterInfo const& ParameterOwner, UMaterialFunctionInterface* Function)
{
	Graph->DeclareSubgraph(Name, NumInputs, Outputs, ParameterOwner, Function);
}

void FMaterialEmitter::Subgraph(const FMaterialSubgraphDeclaration& Declaration)
{
	Graph->DeclareSubgraph(Declaration);
}

MIR::FValueRef FMaterialEmitter::TrySubgraphInput(int32 InputIndex)
{
	return TrySubgraphInput(InputIndex, GetVariant());
}

MIR::FValueRef FMaterialEmitter::TrySubgraphInput(int32 InputIndex, uint64 InVariant)
{
	return ResolveRequestedInput(nullptr, Graph->RequestSubgraphInputValue(InputIndex, InVariant), false);
}

MIR::FValueRef FMaterialEmitter::SubgraphInput(int32 InputIndex)
{
	MIR::FValueRef Value = TrySubgraphInput(InputIndex);
	if (!Value)
	{
		return Value.To(Errorf(TEXT("Missing subgraph input %d."), InputIndex));
	}
	return Value;
}

int32 FMaterialEmitter::FindSubgraphInput(const UMaterialExpression* Reader) const
{
	const FMaterialSubgraphContext* Context = Graph->Current.Context;
	for (int32 InputIndex = 0; InputIndex < Context->NumInputs; ++InputIndex)
	{
		if (Context->Inputs[InputIndex].Reader == Reader)
		{
			return InputIndex;
		}
	}
	return INDEX_NONE;
}

bool FMaterialEmitter::IsSubgraphInputConnected(int32 InputIndex) const
{
	const FMaterialSubgraphContext* Context = Graph->Current.Context;
	if (InputIndex < 0 || InputIndex >= Context->NumInputs)
	{
		return false;
	}
	const FMaterialSubgraphContext::FInput& Input = Context->Inputs[InputIndex];
	return Input.BoundValue || Input.NestedScope || IsInputConnected(Input.Connection);
}

const UMaterialFunctionInterface* FMaterialEmitter::GetSubgraphFunction() const
{
	const FMaterialSubgraphContext* Context = Graph->Current.Context;
	return Context->Function;
}

MIR::EPrecisionFlags FMaterialEmitter::GetSubgraphOutputPrecision() const
{
	return Graph->Current.Context->OutputPrecision;
}

UMaterialExpression* FMaterialEmitter::GetSubgraphExpression() const
{
	return Graph->Current.Context->SubgraphExpression;
}

const FMaterialSubgraphContext* FMaterialEmitter::GetSubgraphContext() const
{
	return Graph->Current.Context;
}

void FMaterialEmitter::ApplySubgraphParameterOverride(FName ParameterName, FMaterialParameterMetadata& InOutMeta) const
{
	Graph->ApplySubgraphParameterOverride(ParameterName, InOutMeta);
}

FMaterialParameterInfo FMaterialEmitter::MakeParameterInfo(FName ParameterName) const
{
	FMaterialParameterInfo Info = Graph->GetCurrentParameterOwner();
	Info.Name = ParameterName;
	return Info;
}

/*---------------------------------- Error handling --------------------------------*/

void FMaterialEmitter::ReportImmediateError(FStringView InMessage)
{
	GetFrontend()->ReportError(GetFrontend()->FormatError(InMessage, {}), nullptr, AllocateReportIndex());
	State = EState::Error;
}

/*---------------------------------- Material checks -------------------------------*/

MIR::FValueRef FMaterialEmitter::CheckMaterialDomainIsAnyOf(TConstArrayView<EMaterialDomain> Domains)
{
	if (Domains.Contains(BaseMaterial->MaterialDomain))
	{
		return {};
	}

	// Report the error message.
	FString ErrorMessage = TEXT("Expression does not support material domain '");
	ErrorMessage += StaticEnum<EMaterialDomain>()->GetValueAsString(BaseMaterial->MaterialDomain);
	ErrorMessage += TEXTVIEW("' (supported are ");

	for (int32 i = 0; i < Domains.Num(); ++i)
	{
		if (i > 0)
		{
			ErrorMessage += TEXTVIEW(", ");
		}
		ErrorMessage += StaticEnum<EMaterialDomain>()->GetValueAsString(Domains[i]);
	}
	ErrorMessage += TEXTVIEW(")");

	return Error(ErrorMessage);
}

MIR::FValueRef FMaterialEmitter::CheckMaterialHasUsageFlag(EMaterialUsage UsageFlag)
{
	if (!MaterialInterface->GetUsageByFlag(UsageFlag))
	{
		return Errorf(TEXT("This expression requires the material to enable usage flags %s."), *StaticEnum<EMaterialUsage>()->GetValueAsString(UsageFlag));
	}
	return {};
}

/*-------------------------------- Material accessors ------------------------------*/

EShaderPlatform FMaterialEmitter::GetShaderPlatform() const
{
	return FMaterialModuleData::Get(GetModule()).ShaderPlatform;
}

const ITargetPlatform* FMaterialEmitter::GetTargetPlatform() const
{
	return ModuleParams->TargetPlatform;
}

ERHIFeatureLevel::Type FMaterialEmitter::GetFeatureLevel() const
{
	return FMaterialModuleData::Get(GetModule()).FeatureLevel;
}

EMaterialQualityLevel::Type FMaterialEmitter::GetQualityLevel() const
{
	return ModuleParams->QualityLevel;
}

bool FMaterialEmitter::IsPreviewMaterial() const
{
	return ModuleParams->bIsPreviewMaterial;
}

bool FMaterialEmitter::IsValidating() const
{
	return ModuleParams->bValidationMode;
}

const FStaticParameterSet* FMaterialEmitter::GetStaticParameterSet() const
{
	return ModuleParams->StaticParameters;
}

const FMaterialShaderMapId* FMaterialEmitter::GetShaderMapId() const
{
	return ModuleParams->ShaderMapId;
}

EMaterialDomain FMaterialEmitter::GetMaterialDomain() const
{
	return FMaterialModuleData::Get(GetModule()).MaterialDomain;
}

MIR::FValueRef FMaterialEmitter::CheckFeatureLevelIsAtLeast(ERHIFeatureLevel::Type MinFeatureLevel)
{
	if (GetFeatureLevel() < MinFeatureLevel)
	{
		FString FeatureLevelName, MinFeatureLevelName;
		GetFeatureLevelName(GetFeatureLevel(), FeatureLevelName);
		GetFeatureLevelName(MinFeatureLevel, MinFeatureLevelName);
		return Errorf(TEXT("Expression not supported with feature level %s. %s or higher required."), *FeatureLevelName, *MinFeatureLevelName);
	}
	return {};
}

MIR::FValueRef FMaterialEmitter::SubsurfaceColorDefault()
{
	// TWOSIDEDFOLIAGE_SUBSURFACECOLOR_HACK
	// TwoSidedFoliage defaults SubsurfaceColor to black (0,0,0) instead of the usual white (1,1,1).
	// The legacy translator keys this off the *compiled* shading models (what survives static switches).
	// We do the same when the declared models decide it up front. Otherwise a static switch might compile
	// TwoSidedFoliage out, which MIR only knows post-analysis, so we defer to a value kind resolved at lower time.

	enum class EDefault { White, Black, Deferred } Default;

	if (!MaterialInterface || !MaterialInterface->IsShadingModelFromMaterialExpression())
	{
		// No expression-driven shading model (or no material at all): the declared field is authoritative, so
		// there is no static-switch ambiguity. Mirror legacy's fallback of the declared models filtered by platform.
		FMaterialShadingModelField ShadingModels = MaterialInterface ? MaterialInterface->GetShadingModels() : FMaterialShadingModelField();
		UMaterialInterface::FilterOutPlatformShadingModels(GetShaderPlatform(), ShadingModels);
		Default = ShadingModels.HasShadingModel(MSM_TwoSidedFoliage) ? EDefault::Black : EDefault::White;
	}
	else
	{
		// Expression-driven: absent TwoSidedFoliage the hack can never apply; if it is the only declared model it
		// always applies. Otherwise a static switch might compile it out, which is only known once the graph is
		// analyzed, so defer the choice to HLSL-lower time when the compiled shading-model set is final.
		const FMaterialShadingModelField DeclaredModels = MaterialInterface->GetShadingModels();
		if (!DeclaredModels.HasShadingModel(MSM_TwoSidedFoliage))
		{
			Default = EDefault::White;
		}
		else
		{
			Default = DeclaredModels.CountShadingModels() == 1 ? EDefault::Black : EDefault::Deferred;
		}
	}

	switch (Default)
	{
		case EDefault::Black:
			return ConstantFloat3({ 0.0f, 0.0f, 0.0f });

		case EDefault::Deferred:
			return Extern<MaterialTranslation::Private::FDeferredSubsurfaceColorDefault>({});

		default: // White
			return ConstantFloat3({ 1.0f, 1.0f, 1.0f });
	}
}

/*-------------------------------- Material parameters -----------------------------*/

FMaterialParameterInfo FMaterialEmitter::GetUniformParameterInfo(FName Name) const
{
	FMaterialParameterInfo ParameterInfo = Graph->GetCurrentParameterOwner();
	ParameterInfo.Name = Name;
	return ParameterInfo;
}

// Returns the uniform that reads Source, declaring it with Declare in the current table data on first use.
// The analysis allocates it in the uniform table of the entry points reading it, which must be the one of the table data.
template <typename DeclareType>
static MIR::FValueRef FindOrDeclareUniform(FMaterialEmitter& Em, const FMaterialUniformSource& Source, DeclareType&& Declare, EMaterialSamplerType SamplerType = SAMPLERTYPE_MAX)
{
	FMaterialUniformSources& UniformSources = FMaterialModuleData::Get(Em.GetModule()).GetActiveUniformTableData().Sources;
	if (MIR::FValue* Uniform = UniformSources.FindUniform(Source))
	{
		// The reuse is an emission of the uniform.
		Em.GetFrontend()->OnValueEmitted(Uniform);
		return Uniform;
	}

	MIR::FValueRef Uniform = Declare();
	if (!Uniform.IsNullOrPoison())
	{
		UniformSources.Add(Source, Uniform, SamplerType);
	}
	return Uniform;
}

MIR::FValueRef FMaterialEmitter::NamedPrimitiveUniform(FName Name, MIR::FValueRef DefaultConstant, EMaterialParameterType ParameterType)
{
	if (DefaultConstant.IsNullOrPoison())
	{
		return DefaultConstant;
	}

	if (!DefaultConstant->Type.AsPrimitive())
	{
		return Error(TEXT("Default value must have primitive type."));
	}

	if (!DefaultConstant->IsConstant())
	{
		return Error(TEXT("Default value is expected to be constant."));
	}

	return FindOrDeclareUniform(*this, { .Type = DefaultConstant->Type, .ParameterInfo = GetUniformParameterInfo(Name), .DefaultValue = DefaultConstant.Value, .ParameterType = ParameterType }, [this, &DefaultConstant]()
	{
		return PrimitiveUniform(DefaultConstant->Type);
	});
}

MIR::FValueRef FMaterialEmitter::TextureUniform(FName Name, UTexture* Texture, MIR::FType Type, EMaterialSamplerType SamplerType)
{
	check(Texture);

	// The legacy translator skips VerifySamplerType for some texture expressions (e.g. UMaterialExpressionTextureObject,
	// UMaterialExpressionTextureObjectParameter -- see UE-68862) because enforcing it breaks existing materials whose
	// authored SamplerType doesn't match the texture. Match that tolerance in the Compatibility mode.
	if (!IsCompatibilityMode())
	{
		FString SamplerTypeError;
		if (!MaterialExpressionUtils::VerifySamplerType(GetShaderPlatform(), GetTargetPlatform(), Texture, SamplerType, SamplerTypeError))
		{
			return Errorf(TEXT("%s"), *SamplerTypeError);
		}
	}

	return EmitTextureUniform(Name, Texture, Type, SamplerType);
}

MIR::FValueRef FMaterialEmitter::TextureUniform(FName Name, USparseVolumeTexture* SparseVolumeTexture, EMaterialSamplerType SamplerType)
{
	check(SparseVolumeTexture);
	return EmitTextureUniform(Name, SparseVolumeTexture, MIR::FType::MakeSparseVolumeTexture(), SamplerType);
}

MIR::FValueRef FMaterialEmitter::UserTypeTextureUniform(FName Name, UObject* TextureObject, MIR::FType Type, EMaterialSamplerType SamplerType, int32 Element)
{
	check(Type.IsUserType());
	return EmitTextureUniform(Name, TextureObject, Type, SamplerType, Element);
}

MIR::FValueRef FMaterialEmitter::UserTypeTextureCollectionUniform(FName Name, UTextureCollection* Texture, MIR::FType Type)
{
	check(Type.IsUserType());
	return EmitTextureCollectionUniform(Name, Texture, Type);
}

MIR::FValueRef FMaterialEmitter::EmitTextureUniform(FName Name, UObject* TextureObject, MIR::FType Type, EMaterialSamplerType SamplerType, int32 Element)
{
	// A texture is one uniform whatever sampler type declares it. The first sampler type is kept.
	return FindOrDeclareUniform(*this, { .Type = Type, .ParameterInfo = GetUniformParameterInfo(Name), .DefaultObject = TextureObject, .Element = Element }, [this, Type, TextureObject]()
	{
		return MIR::FEmitter::TextureUniform(Type, TextureObject);
	}, SamplerType);
}

EMaterialSamplerType FMaterialEmitter::GetTextureSamplerType(MIR::FValueRef Texture) const
{
	// The texture value can be wrapped in side effects.
	const MIR::FValueRef Uniform = MaterialTranslation::GetTextureUniformValue(Texture);
	const MIR::FTextureUniformRef* TextureUniform = Uniform ? Uniform->GetTextureUniform() : nullptr;
	if (!TextureUniform)
	{
		return SAMPLERTYPE_MAX;
	}

	// The sampler type is recorded by the table data that declared the texture.
	FMaterialUniformTableData const* TableData = FMaterialModuleData::Get(GetModule()).FindUniformTableData(TextureUniform);
	return TableData ? TableData->Sources.GetSamplerType(TextureUniform) : SAMPLERTYPE_MAX;
}

MIR::FValueRef FMaterialEmitter::EmitTextureCollectionUniform(FName Name, UTextureCollection* TextureCollection, MIR::FType Type)
{
	return FindOrDeclareUniform(*this, { .Type = Type, .ParameterInfo = GetUniformParameterInfo(Name), .DefaultObject = TextureCollection }, [this, Type, TextureCollection]()
	{
		return MIR::FEmitter::TextureCollectionUniform(Type, TextureCollection);
	});
}

MIR::FValueRef FMaterialEmitter::TextureValueUniform(MIR::FType Type, EMaterialUniformSourceKind Kind, MIR::FValueRef TextureUniform, int32 Element)
{
	if (TextureUniform.IsNullOrPoison())
	{
		return TextureUniform;
	}

	// The side effects the texture value carries stay live through the value read from it.
	if (const MIR::FSideEffect* TextureSideEffect = TextureUniform->As<MIR::FSideEffect>())
	{
		return SideEffect(TextureValueUniform(Type, Kind, TextureUniform.To(TextureSideEffect->PassthroughValue), Element), TextureSideEffect->SideEffectValue);
	}

	const MIR::FTextureUniformRef* Uniform = TextureUniform->GetTextureUniform();
	if (!Uniform || !Uniform->Texture)
	{
		return Error(TEXT("Missing default texture from source parameter"));
	}

	MIR::FValueRef Value = FindOrDeclareUniform(*this, { .Type = Type, .Kind = Kind, .Owner = Uniform, .Element = Element }, [this, Type]()
	{
		return PrimitiveUniform(Type);
	});

	// A value read from a texture (its size, a virtual texture transform) is kept at full precision.
	if (Value.IsNotPoison())
	{
		Value->PrecisionFlags |= MIR::EPrecisionFlags::FullRequested;
	}
	return Value;
}

MIR::FValueRef FMaterialEmitter::ParameterCollectionVector(UMaterialParameterCollection* Collection, int32 VectorIndex)
{
	return Extern<MaterialTranslation::Private::FParameterCollectionVectorExtern>({ .Collection = Collection, .AnalysisCollectionIndex = INDEX_NONE }, ConstantInt(VectorIndex));
}


// The type of frontend objects of a kind, e.g. FMaterialCacheTag. They have no value in the generated code.
struct FMaterialObjectType final : MIR::TUserType<FMaterialObjectType>
{
	const TCHAR* Spelling;

	explicit FMaterialObjectType(const TCHAR* InSpelling)
		: Spelling(InSpelling)
	{
	}

	virtual FString GetSpelling() const override
	{
		return Spelling;
	}

	virtual FStringView GetHLSLSpelling() const override
	{
		return TEXTVIEW("int");
	}
};

MIR::FValueRef FMaterialEmitter::Object(const FMaterialObject& InObject)
{
	check(InObject.Asset || InObject.Kind == EMaterialObject::MaterialCacheTag);
	return Extern<MaterialTranslation::Private::FMaterialObjectExtern>({ .Object = InObject });
}

static UObject* GetParameterValueObject(const FMaterialParameterValue& Value)
{
	switch (Value.Type)
	{
		case EMaterialParameterType::Texture:               return Value.Texture;
		case EMaterialParameterType::Font:                  return Value.Font.Value;
		case EMaterialParameterType::RuntimeVirtualTexture: return Value.RuntimeVirtualTexture;
		case EMaterialParameterType::SparseVolumeTexture:   return Value.SparseVolumeTexture;
		case EMaterialParameterType::TextureCollection:     return Value.TextureCollection;
		case EMaterialParameterType::ParameterCollection:   return Value.ParameterCollection;
		default:                                            return nullptr;
	}
}

MIR::FValueRef FMaterialEmitter::Parameter(FName Name, const FMaterialParameterMetadata& Metadata)
{
	return Parameter(Name, Metadata, FParameterParams());
}

MIR::FValueRef FMaterialEmitter::Parameter(FName Name, const FMaterialParameterMetadata& Metadata, const FParameterParams& Params)
{
	FMaterialParameterMetadata Overridden = Metadata;
	ApplyParameterOverrides(Name, Overridden);

	const FMaterialParameterValue& Value = Overridden.Value;
	const bool bUseCustomPrimitiveData = Overridden.PrimitiveDataIndex != INDEX_NONE;
	switch (Value.Type)
	{
		case EMaterialParameterType::Scalar:
			return bUseCustomPrimitiveData
				? CustomPrimitiveDataFloat1(Overridden.PrimitiveDataIndex, Params.SourceExpression)
				: NamedPrimitiveUniform(Name, ConstantFloat(Value.AsScalar()));

		case EMaterialParameterType::Vector:
		{
			if (bUseCustomPrimitiveData)
			{
				return CustomPrimitiveDataFloat4(Overridden.PrimitiveDataIndex, Params.SourceExpression);
			}
			const FLinearColor Color = Value.AsLinearColor();
			return NamedPrimitiveUniform(Name, ConstantFloat4(UE::Math::TVector4<float>{ Color.R, Color.G, Color.B, Color.A }));
		}

		case EMaterialParameterType::DoubleVector:
			return bUseCustomPrimitiveData
				? Error(TEXT("DoubleVector material parameters do not support custom primitive data."))
				: NamedPrimitiveUniform(Name, ConstantDouble4(Value.AsVector4d()));

		case EMaterialParameterType::StaticSwitch:
		{
			const MIR::FValueRef Constant = ConstantBool(Value.AsStaticSwitch());
			return IsStaticSwitchBranchDynamic(Name, Overridden.bDynamicSwitchParameter) ? NamedPrimitiveUniform(Name, Constant) : Constant;
		}

		case EMaterialParameterType::StaticComponentMask:
			return ConstantBool4(Value.Bool[0], Value.Bool[1], Value.Bool[2], Value.Bool[3]);

		case EMaterialParameterType::Texture:
			return Value.Texture
				? TextureUniform(Name, Value.Texture, Params.SamplerType)
				: Errorf(TEXT("Parameter '%s' has no texture."), *Name.ToString());

		case EMaterialParameterType::Font:
			return FontTextureUniform(Name, Value.Font.Value, Value.Font.Page);

		case EMaterialParameterType::SparseVolumeTexture:
			return Value.SparseVolumeTexture
				? TextureUniform(Name, Value.SparseVolumeTexture, SAMPLERTYPE_LinearColor)
				: Errorf(TEXT("Parameter '%s' has no sparse volume texture."), *Name.ToString());

		case EMaterialParameterType::TextureCollection:
			return Value.TextureCollection
				? TextureCollectionUniform(Name, Value.TextureCollection)
				: Errorf(TEXT("Parameter '%s' has no texture collection."), *Name.ToString());

		case EMaterialParameterType::ParameterCollection:
			return Value.ParameterCollection
				? Object({ .Kind = EMaterialObject::ParameterCollection, .Asset = Value.ParameterCollection })
				: Errorf(TEXT("Parameter '%s' has no parameter collection."), *Name.ToString());

		case EMaterialParameterType::ToonProfile:
			// A toon profile id is a float bound to a toon profile parameter. The id of the default toon profile is zero.
			return NamedPrimitiveUniform(Name, ConstantFloat(0.0f), EMaterialParameterType::ToonProfile);

		case EMaterialParameterType::MaterialCacheField:
			return MaterialTranslation::GetTextureKindTranslator().EmitMaterialCacheFieldParameter(*this, Name);

		case EMaterialParameterType::RuntimeVirtualTexture:
			return Value.RuntimeVirtualTexture
				? Object({ .Kind = EMaterialObject::RuntimeVirtualTexture, .Asset = Value.RuntimeVirtualTexture, .ParameterName = Name })
				: Errorf(TEXT("Parameter '%s' has no runtime virtual texture."), *Name.ToString());

		default:
			return Errorf(TEXT("Parameter '%s' has a type with no value."), *Name.ToString());
	}
}

MIR::FValueRef FMaterialEmitter::ParameterCollectionMember(UMaterialParameterCollection* Collection, const FGuid& ParameterId)
{
	if (!Collection)
	{
		return Error(TEXT("Missing material parameter collection."));
	}

	int32 ParameterIndex = INDEX_NONE;
	int32 ComponentIndex = INDEX_NONE;
	Collection->GetParameterIndex(ParameterId, ParameterIndex, ComponentIndex);
	if (ParameterIndex == INDEX_NONE)
	{
		return Errorf(TEXT("Material parameter collection '%s' has no parameter with id %s."), *Collection->GetName(), *ParameterId.ToString());
	}

	// Material bakes read the default value, including the overrides of derived collections.
	if (IsMaterialExport())
	{
		const FName ParameterName = Collection->GetParameterName(ParameterId);
		bool bParameterFound = false;
		const float ScalarDefaultValue = Collection->GetScalarParameterDefaultValue(ParameterName, bParameterFound);
		if (bParameterFound)
		{
			return ConstantFloat(ScalarDefaultValue);
		}
		const FLinearColor VectorDefaultValue = Collection->GetVectorParameterDefaultValue(ParameterName, bParameterFound);
		if (bParameterFound)
		{
			return ConstantFloat4(FVector4f(VectorDefaultValue));
		}
	}

	// Scalars are packed four per vector.
	const MIR::FValueRef Vector = ParameterCollectionVector(Collection, ParameterIndex);
	return ComponentIndex != INDEX_NONE ? Subscript(Vector, ComponentIndex % 4) : Vector;
}


static bool TryGetRerouteInput(UMaterialExpressionRerouteBase* Reroute, FExpressionInput& OutInput)
{
	if (UMaterialExpressionReroute* SimpleReroute = ::Cast<UMaterialExpressionReroute>(Reroute))
	{
		OutInput = SimpleReroute->Input;
		return true;
	}
	if (UMaterialExpressionNamedRerouteDeclaration* Declaration = ::Cast<UMaterialExpressionNamedRerouteDeclaration>(Reroute))
	{
		OutInput = Declaration->Input;
		return true;
	}
	if (UMaterialExpressionNamedRerouteUsage* Usage = ::Cast<UMaterialExpressionNamedRerouteUsage>(Reroute))
	{
		if (Usage->IsDeclarationValid())
		{
			OutInput = Usage->Declaration->Input;
			return true;
		}
	}
	return false;
}

MIR::FValueRef FMaterialEmitter::CheckInputIsConnected(FExpressionInput& Input, const TCHAR* InputName)
{
	// Iteratively trace through reroute nodes to find the real connected expression.
	FExpressionInput TracedInput = Input;
	TArray<const UMaterialExpression*, TInlineAllocator<4>> Visited;
	while (UMaterialExpressionRerouteBase* Reroute = ::Cast<UMaterialExpressionRerouteBase>(TracedInput.Expression))
	{
		if (Visited.Contains(Reroute))
		{
			TracedInput.Expression = nullptr;
			break;
		}
		
		Visited.Add(Reroute);

		if (!TryGetRerouteInput(Reroute, TracedInput))
		{
			TracedInput.Expression = nullptr;
			break;
		}
	}

	if (!TracedInput.Expression)
	{
		return Errorf(TEXT("Input '%s' must be connected."), InputName);
	}
	return {};
}

MIR::FValueRef FMaterialEmitter::CompileWithDefaultFloat(const FExpressionInput* Input, float Default)
{
	MIR::FValueRef Value = TryInput(Input);
	return Value ? Value : Value.To(ConstantFloat(Default));
}

MIR::FValueRef FMaterialEmitter::CompileWithDefaultBool(const FExpressionInput* Input, bool Default)
{
	MIR::FValueRef Value = TryInput(Input);
	return Value ? Value : Value.To(ConstantBool(Default));
}

MIR::FValueRef FMaterialEmitter::ObjectLocalBoundsUVW()
{
	const MIR::FValueRef AbsoluteWorldPosition = WorldPosition(MaterialTranslation::GetWorldPositionTypeWithOrigin(EPositionOrigin::Absolute));
	const MIR::FValueRef LocalPosition = TransformVector(AbsoluteWorldPosition, MCB_World, MCB_Local, /*bIsPositionTransform=*/true);
	const MIR::FValueRef BoundsMin = Builtin(MaterialBuiltins::ObjectLocalBoundsMin);
	const MIR::FValueRef BoundsMax = Builtin(MaterialBuiltins::ObjectLocalBoundsMax);
	return Saturate(Divide(Subtract(LocalPosition, BoundsMin), Subtract(BoundsMax, BoundsMin)));
}

MIR::FType FMaterialEmitter::TypeFromMaterialValue(EMaterialValueType Type)
{
	switch (Type)
	{
		case MCT_TextureVirtual:
		case MCT_TextureMeshPaint:
		case MCT_MaterialCacheField: return MaterialTranslation::GetTextureKindTranslator().GetType(Type);
		case MCT_MaterialAttributes: return GetMaterialAttributesType();
		case MCT_VoidStatement: return MIR::FType::MakeVoid();
		case MCT_Float: return MIR::FType::MakeFloatScalar(); // MCT_Float represents any scalar or vector, but GetMaterialTypeFromInputType() maps FunctionInput_Scalar to MCT_Float instead of MCT_Float1, so interpret it as a scalar here
		case MCT_Float1: return MIR::FType::MakeFloatScalar();
		case MCT_Float2: return MIR::FType::MakeFloatVector(2);
		case MCT_Float3: return MIR::FType::MakeFloatVector(3);
		case MCT_Float4: return MIR::FType::MakeFloatVector(4);
		case MCT_Texture2D: return MIR::FType::MakeTexture2D();
		case MCT_TextureCube: return MIR::FType::MakeTextureCube();
		case MCT_Texture2DArray: return MIR::FType::MakeTexture2DArray();
		case MCT_TextureCubeArray: return MIR::FType::MakeTextureCubeArray();
		case MCT_VolumeTexture: return MIR::FType::MakeTexture3D();
		case MCT_TextureExternal: return MIR::FType::MakeTextureExternal();
		case MCT_SparseVolumeTexture: return MIR::FType::MakeSparseVolumeTexture();
		case MCT_TextureCollection: return MIR::FType::MakeTextureCollection();
		// A toon profile id is a float. Only the parameter it is read from knows it is one.
		case MCT_ToonProfileId: return MIR::FType::MakeFloatScalar();
		case MCT_ShadingModel: return MIR::FType::MakeIntScalar();
		case MCT_StaticBool: return MIR::FType::MakeBoolScalar();
		case MCT_UInt1: return MIR::FType::MakeIntScalar();
		case MCT_UInt2: return MIR::FType::MakeIntVector(2);
		case MCT_UInt3: return MIR::FType::MakeIntVector(3);
		case MCT_UInt4: return MIR::FType::MakeIntVector(4);
		case MCT_Bool: return MIR::FType::MakeBoolScalar();
		case MCT_LWCScalar: return MIR::FType::MakeDoubleScalar();
		case MCT_LWCVector2: return MIR::FType::MakeDoubleVector(2);
		case MCT_LWCVector3: return MIR::FType::MakeDoubleVector(3);
		case MCT_LWCVector4: return MIR::FType::MakeDoubleVector(4);
		case MCT_Float3x3: return MIR::FType::MakeFloat(3, 3);
		case MCT_Float4x4: return MIR::FType::MakeFloat(4, 4);
		case MCT_LWCMatrix: return MIR::FType::MakeDouble(4, 4);
		case MCT_Substrate: return MaterialTranslation::GetSubstrateTranslator().GetDataType();
		default: UE_MIR_UNREACHABLE();
	}
}

// Module user data mapping each material aggregate to the MIR aggregate declared for it.
struct FMaterialAggregateDeclarations
{
	TMap<const UMaterialAggregate*, const MIR::FAggregate*> Aggregates;

	// Aggregates whose declaration is in progress, used to detect cycles through nested aggregates.
	TSet<const UMaterialAggregate*> InProgress;

	// The MaterialAttributes aggregate, also in Aggregates, kept apart for fast access.
	const MIR::FAggregate* MaterialAttributes = nullptr;
};

static MIR::EAggregateAttributeFlags GetAggregateAttributePrecisionFlags(EMaterialAttributePrecision Precision)
{
	switch (Precision)
	{
		case EMaterialAttributePrecision::Half: return MIR::EAggregateAttributeFlags::HalfPrecision;
		case EMaterialAttributePrecision::Full: return MIR::EAggregateAttributeFlags::FullPrecision;
		default: return MIR::EAggregateAttributeFlags::None;
	}
}

// Returns the MIR flags of the attribute at AttributeIndex of the given material aggregate.
static MIR::EAggregateAttributeFlags GetAggregateAttributeFlags(const UMaterialAggregate* Aggregate, int32 AttributeIndex)
{
	MIR::EAggregateAttributeFlags Flags = GetAggregateAttributePrecisionFlags(Aggregate->Attributes[AttributeIndex].Precision);
	if (Aggregate == MaterialAttributesAggregate::Get())
	{
		switch (MaterialAttributesAggregate::AttributeIndexToMaterialProperty(AttributeIndex))
		{
			// The material template performs side effects between evaluating Normal and the other outputs (the
			// Parameters.WorldNormal write and the Substrate tree reset) that later attributes read back through externs
			// such as PixelNormalWS. Branching Normal on its own lets it be evaluated first.
			case MP_Normal:
				Flags |= MIR::EAggregateAttributeFlags::BranchSeparately;
				break;

			// Custom outputs are only emitted when assigned, so they have no default.
			case MP_CustomOutput:
				Flags |= MIR::EAggregateAttributeFlags::Optional;
				break;

			default:
				break;
		}
	}
	return Flags;
}

// Returns the MIR type of an attribute of the given material aggregate. Returns poison and sets OutError if the
// attribute references a missing or cyclic nested aggregate.
static MIR::FType GetAggregateAttributeType(FMaterialEmitter& Em, const UMaterialAggregate* Aggregate, const FMaterialAggregateAttribute& Attribute, MIR::FValueRef& OutError)
{
	switch (Attribute.Type)
	{
		case EMaterialAggregateAttributeType::Bool1: return MIR::FType::MakeBoolScalar();
		case EMaterialAggregateAttributeType::Bool2: return MIR::FType::MakeBoolVector(2);
		case EMaterialAggregateAttributeType::Bool3: return MIR::FType::MakeBoolVector(3);
		case EMaterialAggregateAttributeType::Bool4: return MIR::FType::MakeBoolVector(4);
		case EMaterialAggregateAttributeType::UInt1: return MIR::FType::MakeIntScalar();
		case EMaterialAggregateAttributeType::UInt2: return MIR::FType::MakeIntVector(2);
		case EMaterialAggregateAttributeType::UInt3: return MIR::FType::MakeIntVector(3);
		case EMaterialAggregateAttributeType::UInt4: return MIR::FType::MakeIntVector(4);
		case EMaterialAggregateAttributeType::Float1: return MIR::FType::MakeFloatScalar();
		case EMaterialAggregateAttributeType::Float2: return MIR::FType::MakeFloatVector(2);
		case EMaterialAggregateAttributeType::Float3: return MIR::FType::MakeFloatVector(3);
		case EMaterialAggregateAttributeType::Float4: return MIR::FType::MakeFloatVector(4);
		case EMaterialAggregateAttributeType::MaterialAttributes: return Em.GetMaterialAttributesType();
		case EMaterialAggregateAttributeType::SubstrateData:
		{
			// The default Substrate translator, as in a process without Engine, has no Substrate data type.
			const MIR::FType Type = MaterialTranslation::GetSubstrateTranslator().GetDataType();
			if (Type.IsPoison())
			{
				OutError = Em.Errorf(TEXT("Material aggregate '%s' attribute '%s' holds Substrate data, but Substrate is not available: no Substrate translator is installed."), *Aggregate->GetName(), *Attribute.Name.ToString());
			}
			return Type;
		}
		case EMaterialAggregateAttributeType::Aggregate:
		{
			if (!Attribute.Aggregate)
			{
				OutError = Em.Errorf(TEXT("Material aggregate '%s' attribute '%s' references a missing aggregate."), *Aggregate->GetName(), *Attribute.Name.ToString());
				return MIR::FType::MakePoison();
			}

			const MIR::FAggregate* Nested = Em.DeclareMaterialAggregate(Attribute.Aggregate, OutError);
			return Nested ? MIR::FType::MakeAggregate(Nested) : MIR::FType::MakePoison();
		}
		default: UE_MIR_UNREACHABLE();
	}
}

MIR::FValueRef FMaterialEmitter::ConstantPrimitive(MIR::FType Type, const FVector4f& Components)
{
	const MIR::FPrimitive Primitive = Type.GetPrimitive();
	check(!Primitive.IsMatrix());
	MIR::FValueRef Values[4];
	for (int32 Index = 0; Index < Primitive.NumComponents(); ++Index)
	{
		Values[Index] = ConstantScalar(Primitive.ScalarKind, Components[Index]);
	}
	return Primitive.IsScalar() ? Values[0] : Vector(Values[0], Values[1], Values[2], Values[3]);
}

// What a material aggregate's constructor reads. Kept in the module user data, as the aggregate is.
struct FMaterialAggregateConstructorContext
{
	// The asset giving the primitive attributes their defaults.
	const UMaterialAggregate* Source = nullptr;

	// Optional. The constructor of the aggregate tried first.
	MIR::FAggregateConstructor Special = nullptr;
};

// Constructs the attributes of a material aggregate left unassigned: with the special constructor of the aggregate, if
// any, then with the default the asset gives a primitive attribute.
static MIR::FValueRef ConstructMaterialAggregateAttribute(MIR::FEmitter& Em, const MIR::FAggregate& Declared, int32 AttributeIndex)
{
	const FMaterialAggregateConstructorContext& Context = *static_cast<const FMaterialAggregateConstructorContext*>(Declared.ConstructorContext);
	if (Context.Special)
	{
		if (const MIR::FValueRef Value = Context.Special(Em, Declared, AttributeIndex))
		{
			return Value;
		}
	}

	// Nested aggregates and matrices get their zero value from MIR.
	const MIR::FType Type = Declared.Attributes[AttributeIndex].Type;
	if (!Type.IsPrimitive() || Type.GetPrimitive().IsMatrix())
	{
		return {};
	}
	return static_cast<FMaterialEmitter&>(Em).ConstantPrimitive(Type, Context.Source->Attributes[AttributeIndex].DefaultValue);
}

// Creates the MIR aggregate of a material aggregate and its attributes in the module user data, declaring the nested
// aggregates its attributes reference. Returns null and sets OutError if an attribute references a missing or cyclic
// nested aggregate.
static const MIR::FAggregate* CreateMaterialAggregateDeclaration(FMaterialEmitter& Em, const UMaterialAggregate* Aggregate, MIR::FAggregateConstructor Special, MIR::FValueRef& OutError)
{
	TArrayView<MIR::FAggregateAttribute> Attributes = Em.ModuleUserData().NewArray<MIR::FAggregateAttribute>(Aggregate->Attributes.Num());
	for (int32 i = 0; i < Attributes.Num(); ++i)
	{
		const FMaterialAggregateAttribute& Attribute = Aggregate->Attributes[i];
		const MIR::FType Type = GetAggregateAttributeType(Em, Aggregate, Attribute, OutError);
		if (Type.IsPoison())
		{
			return nullptr;
		}

		Attributes[i] = {
			.Name = Attribute.Name,
			.Type = Type,
			.Flags = GetAggregateAttributeFlags(Aggregate, i),
		};
	}

	const FMaterialAggregateConstructorContext* Context = Em.ModuleUserData().New<FMaterialAggregateConstructorContext>(FMaterialAggregateConstructorContext{ .Source = Aggregate, .Special = Special });
	return Em.ModuleUserData().New<MIR::FAggregate>(MIR::FAggregate::Declare(Aggregate->GetFName(), Attributes, ConstructMaterialAggregateAttribute, Context));
}

// Records Declared as the MIR equivalent of the given material aggregate in the module user data.
static const MIR::FAggregate* RecordMaterialAggregate(FMaterialEmitter& Em, const UMaterialAggregate* Aggregate, const MIR::FAggregate& Declared)
{
	Declared.Validate();
	Em.ModuleUserData().GetOrSetNew<FMaterialAggregateDeclarations>().Aggregates.Add(Aggregate, &Declared);
	return &Declared;
}

// Returns the MIR aggregate previously declared for the given material aggregate, or null.
static const MIR::FAggregate* FindDeclaredMaterialAggregate(FMaterialEmitter& Em, const UMaterialAggregate* Aggregate)
{
	return Em.ModuleUserData().GetOrSetNew<FMaterialAggregateDeclarations>().Aggregates.FindRef(Aggregate);
}

const MIR::FAggregate* FMaterialEmitter::DeclareMaterialAggregate(const UMaterialAggregate* Aggregate, MIR::FValueRef& OutError)
{
	check(Aggregate);
	if (const MIR::FAggregate* Declared = FindDeclaredMaterialAggregate(*this, Aggregate))
	{
		return Declared;
	}

	checkf(Aggregate != MaterialAttributesAggregate::Get(), TEXT("The MaterialAttributes aggregate must be declared with DeclareMaterialAttributesAggregate() before it is used."));

	// Loaded aggregates have their cycles cleared, but aggregates edited without PostEditChangeProperty (e.g. from
	// scripts) may still be cyclic. Fail rather than recurse forever.
	bool bAlreadyInProgress = false;
	ModuleUserData().GetOrSetNew<FMaterialAggregateDeclarations>().InProgress.Add(Aggregate, &bAlreadyInProgress);
	if (bAlreadyInProgress)
	{
		OutError = Errorf(TEXT("Material aggregate '%s' references itself through its nested aggregates."), *Aggregate->GetName());
		return nullptr;
	}

	const MIR::FAggregate* Declared = CreateMaterialAggregateDeclaration(*this, Aggregate, &MaterialTranslation::ConstructSubstrateAggregateAttribute, OutError);
	ModuleUserData().GetOrSetNew<FMaterialAggregateDeclarations>().InProgress.Remove(Aggregate);
	return Declared ? RecordMaterialAggregate(*this, Aggregate, *Declared) : nullptr;
}

// Emits the value of a MaterialAttributes attribute left unassigned. A few properties have legacy defaults that don't
// follow from the attribute type; the others get the default of the asset.
static MIR::FValueRef ConstructMaterialAttribute(MIR::FEmitter& InEm, const MIR::FAggregate& Aggregate, int32 AttributeIndex)
{
	// The MaterialAttributes aggregate is only declared on material emitters.
	FMaterialEmitter& Em = static_cast<FMaterialEmitter&>(InEm);
	const UMaterial* Material = Em.GetBaseMaterial();
	const bool bIsTangentSpaceNormal = Em.GetMaterialDomain() == MD_DeferredDecal || Material->bTangentSpaceNormal;

	const EMaterialProperty Property = MaterialAttributesAggregate::AttributeIndexToMaterialProperty(AttributeIndex);

	// Texture coordinates default to a pass-through of the vertex texture coordinates, not to a zero value (see FMaterialAttributeDefinition::CompileDefaultValue)
	if ((Property >= MP_CustomizedUVs0) && (Property <= MP_LastCustomizedUVs))
	{
		return Em.TexCoord(Property - MP_CustomizedUVs0);
	}

	switch (Property)
	{
		case MP_Normal:
			return bIsTangentSpaceNormal
				? Em.ConstantFloat3({ 0.0f, 0.f, 1.f })
				: Em.Builtin(MaterialBuiltins::VertexNormal);

		case MP_Tangent:
			return bIsTangentSpaceNormal
				? Em.ConstantFloat3({ 1.0f, 0.f, 0.f })
				: Em.Builtin(MaterialBuiltins::VertexTangent);

		case MP_ShadingModel:
			return Em.ConstantInt((MIR::TInteger)Em.GetMaterialInterface()->GetShadingModels().GetFirstShadingModel());

		case MP_Displacement:
			// Initialize with an out-of-range sentinel (-1) rather than the registered pin default (0.5), so an unconnected
			// pin is distinguishable from a legitimately authored value in [0,1] during usage detection.
			return Em.ConstantFloat(-1.0f);

		case MP_SubsurfaceColor:
			// The attribute is a float4: the color, with the w of the registered default.
			return Em.Vector4(Em.SubsurfaceColorDefault(), Em.ConstantFloat(0.0f));

		default:
			return MaterialTranslation::ConstructSubstrateAggregateAttribute(Em, Aggregate, AttributeIndex);
	}
}

const MIR::FAggregate* FMaterialEmitter::DeclareMaterialAttributesAggregate()
{
	const UMaterialAggregate* MaterialAttributes = MaterialAttributesAggregate::Get();
	checkf(!FindDeclaredMaterialAggregate(*this, MaterialAttributes), TEXT("The MaterialAttributes aggregate is already declared."));

	MIR::FValueRef Error;
	const MIR::FAggregate* Created = CreateMaterialAggregateDeclaration(*this, MaterialAttributes, ConstructMaterialAttribute, Error);
	check(Created);

	const MIR::FAggregate* Declared = RecordMaterialAggregate(*this, MaterialAttributes, *Created);
	ModuleUserData().GetOrSetNew<FMaterialAggregateDeclarations>().MaterialAttributes = Declared;
	return Declared;
}

static const MIR::FAggregate* FindMaterialAttributesAggregate(const MIR::FUserData& ModuleUserData)
{
	const FMaterialAggregateDeclarations* Declarations = ModuleUserData.Get<FMaterialAggregateDeclarations>();
	checkf(Declarations && Declarations->MaterialAttributes, TEXT("The MaterialAttributes aggregate must be declared with DeclareMaterialAttributesAggregate() before it is used."));
	return Declarations->MaterialAttributes;
}

const MIR::FAggregate* FMaterialEmitter::GetMaterialAttributesAggregate()
{
	return FindMaterialAttributesAggregate(ModuleUserData());
}

MIR::FType FMaterialEmitter::GetMaterialAttributesType()
{
	return MIR::FType::MakeAggregate(GetMaterialAttributesAggregate());
}

bool FMaterialEmitter::IsMaterialAttributes(MIR::FType Type)
{
	return Type.AsAggregate() == GetMaterialAttributesAggregate();
}

MIR::FValueRef FMaterialEmitter::DefaultMaterialAttributes()
{
	return Aggregate(GetMaterialAttributesAggregate());
}

MIR::FValueRef FMaterialEmitter::Builtin(FName BuiltinName, TConstArrayView<MIR::FValueRef> Arguments)
{
	if (Arguments.IsEmpty())
	{
		// A zero-argument builtin may be implemented by a feature module instead of its declaration.
		if (MIR::FValueRef Value = TryEmitBakeReplacement(BuiltinName))
		{
			return Value;
		}

		const FMaterialExternalCodeDeclaration* FeatureDeclaration = MaterialExternalCodeRegistry::Get().FindExternalCode(BuiltinName);
		if (FeatureDeclaration && FeatureDeclaration->GetReturnTypeValue() == MCT_TextureMeshPaint)
		{
			return MaterialTranslation::GetTextureKindTranslator().EmitMeshPaintTexture(*this);
		}
	}

	if (Arguments.Num() > MaxBuiltinArguments)
	{
		return Errorf(TEXT("Extern '%s' takes at most %d arguments, got %d."), *BuiltinName.ToString(), MaxBuiltinArguments, Arguments.Num());
	}

	// Extern() takes its arguments as a parameter pack.
	static_assert(MaxBuiltinArguments == 4);
	const MaterialTranslation::Private::FBuiltinExtern Definition(*this, BuiltinName);
	switch (Arguments.Num())
	{
		case 0: return Extern(Definition);
		case 1: return Extern(Definition, Arguments[0]);
		case 2: return Extern(Definition, Arguments[0], Arguments[1]);
		case 3: return Extern(Definition, Arguments[0], Arguments[1], Arguments[2]);
		case 4: return Extern(Definition, Arguments[0], Arguments[1], Arguments[2], Arguments[3]);
		default: UE_MIR_UNREACHABLE();
	}
}

MIR::FValueRef FMaterialEmitter::IsPreviousFrame()
{
	return Extern<MaterialTranslation::Private::FPreviousFrameSwitchExtern>({});
}

MIR::FValueRef FMaterialEmitter::IsRayTracingQuality()
{
	if (!FDataDrivenShaderPlatformInfo::GetSupportsRayTracing(GetShaderPlatform()))
	{
		return ConstantFalse();
	}
	return Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Bool1, MaterialTranslation::Private::RayTracingQualitySwitchHLSL });
}

MIR::FValueRef FMaterialEmitter::IsPathTracingQuality()
{
	return Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Bool1, TEXT("GetPathTracingQualitySwitch()") });
}

MIR::FValueRef FMaterialEmitter::IsPathTracingRayType(EPathTracingRayType Type)
{
	auto IsRay = [this](const TCHAR* Predicate)
	{
		return Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Bool1, Predicate });
	};
	switch (Type)
	{
		case EPathTracingRayType::Shadow:           return IsRay(TEXT("GetPathTracingIsShadow()"));
		case EPathTracingRayType::IndirectDiffuse:  return IsRay(TEXT("GetPathTracingIsIndirectDiffuse()"));
		case EPathTracingRayType::IndirectSpecular: return IsRay(TEXT("GetPathTracingIsIndirectSpecular()"));
		case EPathTracingRayType::IndirectVolume:   return IsRay(TEXT("GetPathTracingIsIndirectVolume()"));
		default:
			break;
	}
	MIR::FValueRef IsOther = IsPathTracingRayType(EPathTracingRayType::Shadow);
	for (const EPathTracingRayType Other : { EPathTracingRayType::IndirectDiffuse, EPathTracingRayType::IndirectSpecular, EPathTracingRayType::IndirectVolume })
	{
		IsOther = Or(IsOther, IsPathTracingRayType(Other));
	}
	return Not(IsOther);
}

MIR::FValueRef FMaterialEmitter::StageSwitch(MIR::FValueRef VertexValue, MIR::FValueRef PixelValue)
{
	if (MIR::FValueRef ErrorValue = Check(VertexValue, PixelValue))
	{
		return ErrorValue;
	}
	if (!PixelValue && !VertexValue)
	{
		return {};
	}

	MIR::FType CommonType;
	if (PixelValue && VertexValue)
	{
		if (MIR::FValueRef ErrorValue = GetCommonType(PixelValue->Type, VertexValue->Type, CommonType))
		{
			return ErrorValue;
		}
		PixelValue = Cast(PixelValue, CommonType);
		VertexValue = Cast(VertexValue, CommonType);
	}
	else
	{
		CommonType = PixelValue ? PixelValue->Type : VertexValue->Type;
	}

	static_assert(MIR::EStage::NumStages == 3);
	TStaticArray<MIR::FValueRef, MIR::EStage::NumStages> ValuePerStage;
	ValuePerStage[MIR::EStage::Stage_Vertex] = VertexValue;
	ValuePerStage[MIR::EStage::Stage_Pixel] = PixelValue;
	ValuePerStage[MIR::EStage::Stage_Compute] = PixelValue;
	return StageSwitch(CommonType, ValuePerStage);
}

MIR::FValueRef FMaterialEmitter::VertexInterpolator(MIR::FValueRef VertexValue)
{
	return IsLightmassExport() ? VertexValue : MIR::FEmitter::VertexInterpolator(VertexValue);
}

bool FMaterialEmitter::IsLightmassExport() const
{
	return ModuleParams->ShaderMapId && EMaterialShaderMapUsage::IsLightmassExport(ModuleParams->ShaderMapId->Usage);
}

bool FMaterialEmitter::IsMaterialExport() const
{
	return ModuleParams->ShaderMapId && EMaterialShaderMapUsage::IsMaterialExport(ModuleParams->ShaderMapId->Usage);
}

MIR::FValueRef FMaterialEmitter::TryEmitBakeReplacement(FName Name)
{
	struct FBakeConstant
	{
		int32 NumComponents;
		FVector4f Value;
	};

	// Particle data does not exist when rendering a material for a bake or for Lightmass.
	static const TMap<FName, FBakeConstant> ParticleConstants =
	{
		{ FName("ParticleRelativeTime"),	{ 1, FVector4f(0.0f, 0.0f, 0.0f, 0.0f) } },
		{ FName("ParticleMotionBlurFade"),	{ 1, FVector4f(1.0f, 0.0f, 0.0f, 0.0f) } },
		{ FName("ParticleRandom"),			{ 1, FVector4f(0.0f, 0.0f, 0.0f, 0.0f) } },
		{ FName("ParticleDirection"),		{ 3, FVector4f(0.0f, 0.0f, 0.0f, 0.0f) } },
		{ FName("ParticleSpeed"),			{ 1, FVector4f(0.0f, 0.0f, 0.0f, 0.0f) } },
		{ FName("ParticleSize"),			{ 2, FVector4f(0.0f, 0.0f, 0.0f, 0.0f) } },
		{ FName("ParticleSpriteRotation"),	{ 2, FVector4f(0.0f, 0.0f, 0.0f, 0.0f) } },
	};

	// Nor do view, light, object or vertex data for Lightmass.
	static const TMap<FName, FBakeConstant> LightmassConstants =
	{
		{ FName("CameraVector"),				{ 3, FVector4f(0.0f, 0.0f, 1.0f, 0.0f) } },
		{ FName("ReflectionVector"),			{ 3, FVector4f(0.0f, 0.0f, -1.0f, 0.0f) } },
		{ FName("LightVector"),					{ 3, FVector4f(1.0f, 0.0f, 0.0f, 0.0f) } },
		{ FName("ObjectRadius"),				{ 1, FVector4f(500.0f, 0.0f, 0.0f, 0.0f) } },
		{ FName("ObjectBounds"),				{ 3, FVector4f(0.0f, 0.0f, 0.0f, 0.0f) } },
		{ FName("PreSkinnedLocalBoundsHalf"),	{ 3, FVector4f(0.0f, 0.0f, 0.0f, 0.0f) } },
		{ FName("PreSkinnedLocalBoundsFull"),	{ 3, FVector4f(0.0f, 0.0f, 0.0f, 0.0f) } },
		{ FName("PreSkinnedLocalBoundsMin"),	{ 3, FVector4f(0.0f, 0.0f, 0.0f, 0.0f) } },
		{ FName("PreSkinnedLocalBoundsMax"),	{ 3, FVector4f(0.0f, 0.0f, 0.0f, 0.0f) } },
		{ FName("PreSkinnedPosition"),			{ 3, FVector4f(0.0f, 0.0f, 0.0f, 0.0f) } },
		{ FName("PreSkinnedNormal"),			{ 3, FVector4f(0.0f, 0.0f, 1.0f, 0.0f) } },
		{ FName("VertexColor"),					{ 4, FVector4f(1.0f, 1.0f, 1.0f, 1.0f) } },
		{ FName("DecalColor"),					{ 4, FVector4f(1.0f, 1.0f, 1.0f, 1.0f) } },
		{ FName("DecalLifetimeOpacity"),		{ 1, FVector4f(0.0f, 0.0f, 0.0f, 0.0f) } },
	};

	const bool bIsLightmassExport = IsLightmassExport();
	if (!bIsLightmassExport && !IsMaterialExport())
	{
		return {};
	}

	// Lightmass renders the input of the Lightmass Replace expression, which the code reads with this declaration.
	static const FName NAME_LightmassReplace("LightmassReplace");
	if (bIsLightmassExport && Name == NAME_LightmassReplace)
	{
		return ConstantBool(true);
	}

	const FBakeConstant* Constant = ParticleConstants.Find(Name);
	if (!Constant && bIsLightmassExport)
	{
		Constant = LightmassConstants.Find(Name);
	}
	if (Constant)
	{
		switch (Constant->NumComponents)
		{
			case 1:		return ConstantFloat(Constant->Value.X);
			case 2:		return ConstantFloat2({ Constant->Value.X, Constant->Value.Y });
			case 3:		return ConstantFloat3({ Constant->Value.X, Constant->Value.Y, Constant->Value.Z });
			default:	return ConstantFloat4(Constant->Value);
		}
	}

	// A material bake renders the mesh flattened on its UV layout, so it looks at each texel along the vertex normal.
	static const FName NAME_CameraVector("CameraVector");
	static const FName NAME_ReflectionVector("ReflectionVector");
	if (!bIsLightmassExport && (Name == NAME_CameraVector || Name == NAME_ReflectionVector))
	{
		return Builtin(MaterialBuiltins::VertexNormal);
	}
	return {};
}

// Material bakes pass the local position of the baked mesh in texture coordinates 6 and 7, see FHLSLMaterialTranslator::MaterialBakingWorldPosition.
static MIR::FValueRef MaterialBakingWorldPosition(FMaterialEmitter& Em)
{
	MIR::FValueRef LocalPosition = Em.Vector3(Em.TexCoord(6), Em.Subscript(Em.TexCoord(7), 0));
	return Em.Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Double3, TEXT("TransformLocalPositionTo<PREV>World(Parameters, $0)") }, LocalPosition);
}

MIR::FValueRef FMaterialEmitter::EmitTextureUniformValue(MIR::FValueRef Value)
{
	if (Value && MaterialTranslation::IsTextureKindTexture(Value->Type))
	{
		return MaterialTranslation::GetTextureKindTranslator().EmitUniformValue(*this, Value);
	}
	return Value;
}

MIR::FValueRef FMaterialEmitter::TextureUniform(FName Name, UTexture* Texture, EMaterialSamplerType SamplerType)
{
	check(Texture);
	const EMaterialValueType MaterialType = Texture->GetMaterialType();
	if (MaterialType == MCT_TextureVirtual)
	{
		return MaterialTranslation::GetTextureKindTranslator().EmitTextureUniform(*this, Name, Texture, SamplerType);
	}
	return TextureUniform(Name, Texture, TypeFromMaterialValue(MaterialType), SamplerType);
}

static EMaterialSamplerType DemoteRegularTextureSamplerType(EMaterialSamplerType SamplerType)
{
	switch (SamplerType)
	{
		case SAMPLERTYPE_VirtualColor: return SAMPLERTYPE_Color;
		case SAMPLERTYPE_VirtualGrayscale: return SAMPLERTYPE_Grayscale;
		case SAMPLERTYPE_VirtualAlpha: return SAMPLERTYPE_Alpha;
		case SAMPLERTYPE_VirtualNormal: return SAMPLERTYPE_Normal;
		case SAMPLERTYPE_VirtualMasks: return SAMPLERTYPE_Masks;
		case SAMPLERTYPE_VirtualLinearColor: return SAMPLERTYPE_LinearColor;
		case SAMPLERTYPE_VirtualLinearGrayscale: return SAMPLERTYPE_LinearGrayscale;
		default: return SamplerType;
	}
}

static MIR::FTextureSampleAttributes GetRegularTextureSampleAttributes(const FMaterialEmitter& Em, MIR::FValueRef Texture, const MIR::FTextureSampleAttributes& Attributes)
{
	MIR::FTextureSampleAttributes Result = Attributes;
	if (Result.SamplerType == SAMPLERTYPE_MAX)
	{
		Result.SamplerType = Em.GetTextureSamplerType(Texture);
	}
	Result.SamplerType = DemoteRegularTextureSamplerType(Result.SamplerType);
	return Result;
}

static MIR::ETextureReadMode TextureGatherModeToMIR(::ETextureGatherMode Mode)
{
	switch (Mode)
	{
		case TGM_Red: return MIR::ETextureReadMode::GatherRed;
		case TGM_Green: return MIR::ETextureReadMode::GatherGreen;
		case TGM_Blue: return MIR::ETextureReadMode::GatherBlue;
		case TGM_Alpha: return MIR::ETextureReadMode::GatherAlpha;
		default: UE_MIR_UNREACHABLE();
	}
}

// Wraps TextureRead with texture streaming analysis markup in the pixel stage only, read by the texture streaming
// build and the DVSM_MaterialTextureScaleAccuracy view mode when TEX_COORD_SCALE_ANALYSIS is enabled.
// A table data other than the root has no referenced textures the streaming build could attribute the sample to, so it gets no markup.
static MIR::FValueRef EmitTextureStreamingMarkup(FMaterialEmitter& Em, MIR::FValueRef Texture, MIR::FValueRef TexCoords, MIR::FValueRef TextureRead)
{
	if (!Texture || !TexCoords || !TextureRead || !MaterialTranslation::GetTextureObject(Texture))
	{
		return TextureRead;
	}

	if (!FMaterialModuleData::Get(Em.GetModule()).GetActiveUniformTableData().IsRoot())
	{
		return TextureRead;
	}

	const MIR::FValueRef FloatUV = Em.CastToFloatKind(TexCoords);
	const MIR::FValueRef PreSampleStore = Em.Extern<MaterialTranslation::Private::FStoreTexCoordScaleExtern>({}, FloatUV, Texture);
	const MIR::FValueRef PostSampleStore = Em.Extern<MaterialTranslation::Private::FStoreTexSampleExtern>({}, TextureRead, Texture);
	const MIR::FValueRef Wrapped = Em.SideEffect(Em.SideEffect(TextureRead, PreSampleStore), PostSampleStore);

	return Em.StageSwitch(TextureRead->Type, /*Vertex*/ TextureRead, /*Pixel*/ Wrapped, /*Compute*/ TextureRead);
}

MIR::FValueRef FMaterialEmitter::SampleTexture(MIR::FValueRef Texture, MIR::FValueRef TexCoords, const FTextureSampleParams& Params)
{
	if (!Texture || !TexCoords)
	{
		return {};
	}

	const EMaterialSamplerType SamplerType = Params.SamplerType == SAMPLERTYPE_MAX ? GetTextureSamplerType(Texture) : Params.SamplerType;

	// Compatibility mode skips this check at the uniform, so verify at the sample, like legacy.
	if (IsCompatibilityMode())
	{
		MIR::FValueRef Uniform = MaterialTranslation::GetTextureUniformValue(Texture);
		MIR::FTextureUniformRef const* UniformValue = Uniform ? Uniform->GetTextureUniform() : nullptr;
		UTexture const* SampledTexture = UniformValue ? ::Cast<UTexture>(UniformValue->Texture) : nullptr;
		FString SamplerTypeError;
		if (SampledTexture && !MaterialExpressionUtils::VerifySamplerType(GetShaderPlatform(), GetTargetPlatform(), SampledTexture, SamplerType, SamplerTypeError))
		{
			return Errorf(TEXT("%s"), *SamplerTypeError);
		}
	}

	MIR::FTextureSampleAttributes Attrs{ Params.Precision, Params.SamplerSourceMode };
	Attrs.SamplerType = SamplerType;
	UObject* TextureObject = MaterialTranslation::GetTextureObject(Texture);
	if (!TextureObject)
	{
		// Externs (e.g. mesh-paint VT) have no sampler asset, so SSM_FromTextureAsset falls back to a shared sampler.
		if (Attrs.SamplerSourceMode == SSM_FromTextureAsset && Texture->IsA(MIR::VK_Extern) && !MaterialTranslation::GetTextureKindTranslator().IsTextureFromCollection(Texture))
		{
			Attrs.SamplerSourceMode = SSM_Wrap_WorldGroupSettings;
		}
	}

	MIR::FValueRef Read;
	if (Params.GatherMode != TGM_None)
	{
		if (Params.Mip.Mode != TMVM_None)
		{
			return Errorf(TEXT("Texture gather does not support mipmap overrides (it implicitly accesses a specific mip)."));
		}

		Read = TextureGather(Texture, TexCoords, TextureGatherModeToMIR(Params.GatherMode), Attrs);
	}
	else
	{
		// Automatic view mip bias is not supported on mobile or non-2D textures, and only on surface/decal materials.
		const EMaterialValueType TextureType = TextureObject ? MaterialTranslation::GetTextureMaterialValueType(TextureObject) : MaterialTranslation::MaterialValueTypeFromMIRType(Texture->Type);
		const EMaterialDomain MaterialDomain = GetMaterialDomain();
		const bool bAutomaticViewMipBias = Params.bAutomaticViewMipBias
			&& GetFeatureLevel() >= ERHIFeatureLevel::SM5
			&& (TextureType & (MCT_Texture2D | MCT_TextureVirtual | MCT_TextureMeshPaint))
			&& (MaterialDomain == MD_Surface || MaterialDomain == MD_DeferredDecal);

		switch (Params.Mip.Mode)
		{
			case TMVM_None:
				Read = TextureSample(Texture, TexCoords, bAutomaticViewMipBias, Attrs);
				break;

			case TMVM_MipBias:
				Read = TextureSampleBias(Texture, TexCoords, Params.Mip.Value, bAutomaticViewMipBias, Attrs);
				break;

			case TMVM_MipLevel:
				Read = TextureSampleLevel(Texture, TexCoords, Params.Mip.Value, bAutomaticViewMipBias, Attrs);
				break;

			case TMVM_Derivative:
			{
				const MIR::FValueRef TexCoordsDdx = CastToFloatKind(Cast(Params.Mip.Ddx, TexCoords->Type));
				const MIR::FValueRef TexCoordsDdy = CastToFloatKind(Cast(Params.Mip.Ddy, TexCoords->Type));
				if (!TexCoordsDdx || !TexCoordsDdy)
				{
					return {};
				}
				Read = TextureSampleGrad(Texture, TexCoords, TexCoordsDdx, TexCoordsDdy, bAutomaticViewMipBias, Attrs);
				break;
			}

			default:
				UE_MIR_UNREACHABLE();
		}
	}

	return EmitTextureStreamingMarkup(*this, Texture, TexCoords, Read);
}

MIR::FValueRef FMaterialEmitter::TextureStreamingCoordinates(MIR::FValueRef Texture, MIR::FValueRef TexCoords)
{
	return Extern<MaterialTranslation::Private::FStoreTexCoordScaleExtern>({}, TexCoords, Texture);
}

MIR::FValueRef FMaterialEmitter::FontTextureUniform(FName Name, UFont* Font, int32 Page)
{
	if (!Font)
	{
		return Error(TEXT("Missing input Font"));
	}
	if (Font->FontCacheType == EFontCacheType::Runtime)
	{
		return Errorf(TEXT("Font '%s' is runtime cached, but only offline cached fonts can be sampled"), *Font->GetName());
	}
	if (!Font->Textures.IsValidIndex(Page))
	{
		return Errorf(TEXT("Invalid font page %d. Max allowed is %d"), Page, Font->Textures.Num());
	}

	auto [bSuccess, Texture, SamplerType, ErrorOutput] = MaterialExpressionUtils::GetFontPageTexture(Font, Page, UE::MaterialBuild::GetEngineHost().GetDefaultTexture(), GetShaderPlatform(), GetTargetPlatform());
	if (!bSuccess)
	{
		return Errorf(TEXT("%s"), *ErrorOutput);
	}
	return TextureUniform(Name, Texture, SamplerType);
}

MIR::FValueRef FMaterialEmitter::TextureGather(MIR::FValueRef Texture, MIR::FValueRef TexCoord, MIR::ETextureReadMode GatherMode, const MIR::FTextureSampleAttributes& Attributes, bool bEnableFeedback)
{
	if (!Texture || !TexCoord)
	{
		return {};
	}
	if (MIR::FValueRef ErrorValue = Check(Texture, TexCoord))
	{
		return ErrorValue;
	}
	if (MaterialTranslation::IsTextureKindTexture(Texture->Type))
	{
		return MaterialTranslation::GetTextureKindTranslator().EmitGather(*this, Texture, TexCoord, GatherMode, Attributes, bEnableFeedback);
	}
	return MIR::FEmitter::TextureGather(Texture, TexCoord, GatherMode, GetRegularTextureSampleAttributes(*this, Texture, Attributes));
}

MIR::FTextureViewMipBias FMaterialEmitter::ViewMipBias()
{
	return { .Bias = Builtin(MaterialBuiltins::MaterialTextureMipBias), .DerivativeScale = Builtin(MaterialBuiltins::MaterialTextureDerivativeMultiply) };
}

// The view mip bias of a regular texture sample, none without an automatic view mip bias.
static MIR::FTextureViewMipBias GetViewMipBias(FMaterialEmitter& Em, bool bAutomaticViewMipBias)
{
	return bAutomaticViewMipBias ? Em.ViewMipBias() : MIR::FTextureViewMipBias{};
}

MIR::FValueRef FMaterialEmitter::TextureSample(MIR::FValueRef Texture, MIR::FValueRef TexCoord, bool bAutomaticViewMipBias, const MIR::FTextureSampleAttributes& Attributes, bool bEnableFeedback)
{
	if (!Texture || !TexCoord)
	{
		return {};
	}
	if (MIR::FValueRef ErrorValue = Check(Texture, TexCoord))
	{
		return ErrorValue;
	}
	if (MaterialTranslation::IsTextureKindTexture(Texture->Type))
	{
		return MaterialTranslation::GetTextureKindTranslator().EmitSample(*this, Texture, TexCoord, bAutomaticViewMipBias, Attributes, bEnableFeedback);
	}
	return MIR::FEmitter::TextureSample(Texture, TexCoord, GetViewMipBias(*this, bAutomaticViewMipBias), GetRegularTextureSampleAttributes(*this, Texture, Attributes));
}

MIR::FValueRef FMaterialEmitter::TextureSampleLevel(MIR::FValueRef Texture, MIR::FValueRef TexCoord, MIR::FValueRef MipLevel, bool bAutomaticViewMipBias, const MIR::FTextureSampleAttributes& Attributes, bool bEnableFeedback)
{
	if (!Texture || !TexCoord || !MipLevel)
	{
		return {};
	}
	if (MIR::FValueRef ErrorValue = Check(Texture, TexCoord, MipLevel))
	{
		return ErrorValue;
	}
	if (MaterialTranslation::IsTextureKindTexture(Texture->Type))
	{
		return MaterialTranslation::GetTextureKindTranslator().EmitSampleLevel(*this, Texture, TexCoord, MipLevel, bAutomaticViewMipBias, Attributes, bEnableFeedback);
	}
	return MIR::FEmitter::TextureSampleLevel(Texture, TexCoord, MipLevel, GetViewMipBias(*this, bAutomaticViewMipBias), GetRegularTextureSampleAttributes(*this, Texture, Attributes));
}

MIR::FValueRef FMaterialEmitter::TextureSampleBias(MIR::FValueRef Texture, MIR::FValueRef TexCoord, MIR::FValueRef MipBias, bool bAutomaticViewMipBias, const MIR::FTextureSampleAttributes& Attributes, bool bEnableFeedback)
{
	if (!Texture || !TexCoord || !MipBias)
	{
		return {};
	}
	if (MIR::FValueRef ErrorValue = Check(Texture, TexCoord, MipBias))
	{
		return ErrorValue;
	}
	if (MaterialTranslation::IsTextureKindTexture(Texture->Type))
	{
		return MaterialTranslation::GetTextureKindTranslator().EmitSampleBias(*this, Texture, TexCoord, MipBias, bAutomaticViewMipBias, Attributes, bEnableFeedback);
	}
	return MIR::FEmitter::TextureSampleBias(Texture, TexCoord, MipBias, GetViewMipBias(*this, bAutomaticViewMipBias), GetRegularTextureSampleAttributes(*this, Texture, Attributes));
}

MIR::FValueRef FMaterialEmitter::TextureSampleGrad(MIR::FValueRef Texture, MIR::FValueRef TexCoord, MIR::FValueRef TexCoordDdx, MIR::FValueRef TexCoordDdy, bool bAutomaticViewMipBias, const MIR::FTextureSampleAttributes& Attributes, bool bEnableFeedback)
{
	if (!Texture || !TexCoord || !TexCoordDdx || !TexCoordDdy)
	{
		return {};
	}
	if (MIR::FValueRef ErrorValue = Check(Texture, TexCoord, TexCoordDdx, TexCoordDdy))
	{
		return ErrorValue;
	}
	if (MaterialTranslation::IsTextureKindTexture(Texture->Type))
	{
		return MaterialTranslation::GetTextureKindTranslator().EmitSampleGrad(*this, Texture, TexCoord, TexCoordDdx, TexCoordDdy, bAutomaticViewMipBias, Attributes, bEnableFeedback);
	}
	return MIR::FEmitter::TextureSampleGrad(Texture, TexCoord, TexCoordDdx, TexCoordDdy, GetViewMipBias(*this, bAutomaticViewMipBias), GetRegularTextureSampleAttributes(*this, Texture, Attributes));
}

MIR::FValueRef FMaterialEmitter::CustomHLSLTextureInput(MIR::FValueRef Value)
{
	if (Value && MaterialTranslation::IsTextureKindTexture(Value->Type))
	{
		return MaterialTranslation::GetTextureKindTranslator().EmitCustomHLSLInput(*this, Value);
	}
	return Value;
}

MIR::FValueRef FMaterialEmitter::TextureCollectionUniform(FName Name, UTextureCollection* TextureCollection)
{
	if (TextureCollection && TextureCollection->IsVirtualCollection())
	{
		return MaterialTranslation::GetTextureKindTranslator().EmitCollectionUniform(*this, Name, TextureCollection);
	}
	return EmitTextureCollectionUniform(Name, TextureCollection, MIR::FType::MakeTextureCollection());
}

MIR::FValueRef FMaterialEmitter::TextureFromCollection(MIR::FValueRef Collection, MIR::FValueRef Index, MIR::FType MemberType)
{
	if (!Collection || !Index)
	{
		return {};
	}
	if (MIR::FValueRef ErrorValue = Check(Collection, Index))
	{
		return ErrorValue;
	}
	if (MaterialTranslation::IsTextureKindCollection(Collection->Type))
	{
		return MaterialTranslation::GetTextureKindTranslator().EmitTextureFromCollection(*this, Collection, Index, MemberType);
	}
	return MIR::FEmitter::TextureFromCollection(Collection, Index, MemberType);
}

MIR::FValueRef FMaterialEmitter::TextureCollectionCount(MIR::FValueRef Collection)
{
	if (Collection && MaterialTranslation::IsTextureKindCollection(Collection->Type))
	{
		return MaterialTranslation::GetTextureKindTranslator().EmitCollectionCount(*this, Collection);
	}
	return MIR::FEmitter::TextureCollectionCount(Collection);
}

enum class ETextureProperty : uint8
{
	Size,
	TexelSize,
	ResidentSize,
};

static MIR::FValueRef EmitTextureProperty(FMaterialEmitter& Em, MIR::FValueRef TextureValue, ETextureProperty Property)
{
	if (MIR::FValueRef ErrorValue = Em.Check(TextureValue))
	{
		return ErrorValue;
	}
	if (!TextureValue)
	{
		return {};
	}

	const bool bTexelSizeInUVSpace = Property == ETextureProperty::TexelSize;
	const EMaterialUniformSourceKind ValueKind = bTexelSizeInUVSpace ? EMaterialUniformSourceKind::TexelSize : EMaterialUniformSourceKind::TextureSize;

	UObject* SourceParameterTexture = MaterialTranslation::GetTextureObject(TextureValue);
	if (MaterialTranslation::GetTextureKindTranslator().IsTextureFromCollection(TextureValue))
	{
		return Em.Errorf(TEXT("Texture size is not available for virtual texture collections."));
	}

	if (TextureValue->IsA(MIR::VK_TextureFromCollection))
	{
		const TCHAR* TextureSizeCode = nullptr;
		MIR::EExternSimpleType ResultType = MIR::EExternSimpleType::Float3;

		switch (TextureValue->Type.GetKind())
		{
			case MIR::ETypeKind::Texture2D:
				TextureSizeCode = TEXT("TextureSizeFromCollection_Texture2D($0)");
				ResultType = MIR::EExternSimpleType::Float2;
				break;

			case MIR::ETypeKind::Texture2DArray:
				TextureSizeCode = TEXT("TextureSizeFromCollection_Texture2DArray($0)");
				break;

			case MIR::ETypeKind::Texture3D:
				TextureSizeCode = TEXT("TextureSizeFromCollection_Texture3D($0)");
				break;

			default:
				return Em.Errorf(TEXT("Texture size is only available for Texture2D, Texture2DArray and VolumeTexture collections."));
		}

		MIR::FValueRef SizeValue = Em.Extern<MIR::FExternSimpleHLSL>({ ResultType, TextureSizeCode }, TextureValue);
		return bTexelSizeInUVSpace ? Em.Extern<MIR::FExternSimpleHLSL>({ ResultType, TEXT("(1.0f / $0)") }, SizeValue) : SizeValue;
	}

	if (Property == ETextureProperty::ResidentSize)
	{
		const MIR::ETypeKind TextureKind = TextureValue->Type.GetKind();
		if (TextureKind != MIR::ETypeKind::Texture2D && TextureKind != MIR::ETypeKind::Texture2DArray && TextureKind != MIR::ETypeKind::Texture3D)
		{
			return Em.Errorf(TEXT("Resident texture size is only available for Texture2D, Texture2DArray and VolumeTexture."));
		}

		const MIR::EExternSimpleType ResultType = TextureKind == MIR::ETypeKind::Texture2D ? MIR::EExternSimpleType::Float2 : MIR::EExternSimpleType::Float3;
		return Em.Extern<MIR::FExternSimpleHLSL>({ ResultType, TEXT("GetTextureResidentSize($0)") }, TextureValue);
	}

	if (!SourceParameterTexture)
	{
		return Em.Errorf(TEXT("Missing default texture from source parameter"));
	}

	const EMaterialValueType TextureType = MaterialTranslation::GetTextureMaterialValueType(SourceParameterTexture);
	const EMaterialValueType PropertyType = MaterialTranslation::GetTexturePropertyValueType(TextureType);

	return Em.TextureValueUniform(Em.TypeFromMaterialValue(PropertyType), ValueKind, Em.EmitTextureUniformValue(TextureValue));
}

MIR::FValueRef FMaterialEmitter::TextureSize(MIR::FValueRef Texture)
{
	return EmitTextureProperty(*this, Texture, ETextureProperty::Size);
}

MIR::FValueRef FMaterialEmitter::TextureTexelSize(MIR::FValueRef Texture)
{
	return EmitTextureProperty(*this, Texture, ETextureProperty::TexelSize);
}

MIR::FValueRef FMaterialEmitter::TextureResidentSize(MIR::FValueRef Texture)
{
	return EmitTextureProperty(*this, Texture, ETextureProperty::ResidentSize);
}

MIR::FValueRef FMaterialEmitter::SampleCurveAtlas(UCurveLinearColorAtlas* Atlas, MIR::FValueRef Row, MIR::FValueRef Time, MIR::EPrecisionFlags Precision)
{
	// The atlas may be a virtual texture, so route it through the frontend.
	const MIR::FValueRef AtlasTexture = TextureUniform(NAME_None, Atlas, SAMPLERTYPE_LinearColor);

	const MIR::FValueRef AtlasSize = TextureValueUniform(MIR::FType::MakeFloatVector(2), EMaterialUniformSourceKind::TextureSize, EmitTextureUniformValue(AtlasTexture));
	const MIR::FValueRef AtlasWidth = Subscript(AtlasSize, 0);
	const MIR::FValueRef AtlasHeight = Subscript(AtlasSize, 1);

	// Maps [0, 1] to the centers of the first and last pixels of the row: (t * (width - 1) + 0.5) / width. The atlas has
	// no mips, so that's exact.
	const MIR::FValueRef U = Divide(Add(Multiply(CastToFloat(Time, 1), Subtract(AtlasWidth, ConstantFloat(1.0f))), ConstantFloat(0.5f)), AtlasWidth);

	const MIR::FValueRef V = Divide(Add(Row, ConstantFloat(0.5f)), AtlasHeight);

	return TextureSample(AtlasTexture, Vector2(U, V), false, {
		.Precision = Precision,
		.SamplerSourceMode = SSM_Clamp_WorldGroupSettings,
		.SamplerType = SAMPLERTYPE_LinearColor,
	});
}

MIR::FValueRef FMaterialEmitter::TexCoord(int32 Index)
{
	if (Index < 0)
	{
		return Errorf(TEXT("Texture coordinate %d out of bounds (minimum index is 0)"), Index);
	}
	if (Index >= 8)
	{
		return Errorf(TEXT("Texture coordinate %d out of bounds (maximum index is 7)"), Index);
	}

	MIR::FValueRef Result = Extern<MaterialTranslation::Private::FTexCoord>({ Index });

	// Force TexCoord to full precision. Most TexCoord consumers are texture reads using the raw value, where the
	// TexCoord precision doesn't affect perf in any way, and TexCoord precision importantly doesn't propagate
	// through texture reads to affect anything else downstream.  TexCoord math is especially precision sensitive
	// due to tiling, where UV values above 64 or so start to show visible quantization.  Authors who want a
	// half-precision UV chain can apply explicit Half markup to the TextureCoordinate expression.
	if (Result.IsValid())
	{
		Result->PrecisionFlags |= MIR::EPrecisionFlags::FullRequested;
	}
	return Result;
}

MIR::FValueRef FMaterialEmitter::PotentiallyManipulatedTexCoord(MIR::FValueRef SourceUV)
{
	if (!SourceUV)
	{
		return SourceUV;
	}

	return Extern<MaterialTranslation::Private::FPotentiallyManipulatedTexCoordMarker>({ SourceUV->Type }, SourceUV);
}

MIR::FValueRef FMaterialEmitter::LocalPosition(ELocalPositionOrigin LocalOrigin, EPositionIncludedOffsets IncludedOffsets)
{
	// ELocalPositionOrigin::InstancePreSkinning uses a plain material-decl extern with no offset variants.
	if (LocalOrigin == ELocalPositionOrigin::InstancePreSkinning)
	{
		return Builtin(MaterialBuiltins::PreSkinnedPosition);
	}

	if ((int32)LocalOrigin >= 3)
	{
		return Errorf(TEXT("Unsupported LocalPositionOrigin with value '%s'."), *UEnum::GetValueAsString(LocalOrigin));
	}
	if ((int32)IncludedOffsets >= 2)
	{
		return Errorf(TEXT("Unsupported PositionIncludedOffsets with value '%s'."), *UEnum::GetValueAsString(IncludedOffsets));
	}

	return Extern<MaterialTranslation::Private::FLocalPosition>({ LocalOrigin == ELocalPositionOrigin::Instance, IncludedOffsets == EPositionIncludedOffsets::IncludeOffsets });
}

MIR::FValueRef FMaterialEmitter::WorldPosition(EWorldPositionIncludedOffsets WorldPositionShaderOffset)
{
	// Lightmass has no positions and material bakes render the mesh flattened on its UV layout, so the latter read the
	// position of the baked mesh instead. Both ignore the requested offsets and origin, like the legacy translator.
	if (IsLightmassExport() || IsMaterialExport())
	{
		const bool bIsLWC = (WorldPositionShaderOffset == WPT_Default || WorldPositionShaderOffset == WPT_ExcludeAllShaderOffsets) && MaterialTranslation::IsLWCEnabled();
		MIR::FValueRef BakedWorldPosition = IsLightmassExport() ? ConstantFloat3({ 0.0f, 0.0f, 0.0f }) : MaterialBakingWorldPosition(*this);
		return Cast(BakedWorldPosition, bIsLWC ? MIR::FType::MakeDoubleVector(3) : MIR::FType::MakeFloatVector(3));
	}

	MIR::FValueRef WorldPosition = Extern<MaterialTranslation::Private::FWorldPosition>({ WorldPositionShaderOffset });

	// Allow world position based math to be reduced to half precision when passed through a bounded output operator
	// (saturate, smoothstep, step, frac, sin, cos, fmod), similar to Time dependent math.  World position is one
	// of the most common sources of full precision math (world space interpolation gradients), so automating this
	// optimizes a lot of common cases without needing manual artist tagging.
	WorldPosition->PrecisionFlags |= MIR::EPrecisionFlags::Unbounded;

	// CastToNonLWCIfDisabled
	if (!MaterialTranslation::IsLWCEnabled())
	{
		WorldPosition = CastToFloatKind(WorldPosition);
	}

	return WorldPosition;
}

MIR::FValueRef FMaterialEmitter::WorldPositionOrDefault(MIR::FValueRef InWorldPosition, EPositionOrigin PositionOrigin)
{
	if (PositionOrigin != EPositionOrigin::Absolute && PositionOrigin != EPositionOrigin::CameraRelative)
	{
		return Error(TEXT("Invalid EPositionOrigin enum value."));
	}
	if (InWorldPosition)
	{
		// Sanitize the explicitly provided input to the correct vector type if needed.
		return Cast(InWorldPosition, PositionOrigin == EPositionOrigin::Absolute ? MIR::FType::MakeDoubleVector(3) : MIR::FType::MakeFloatVector(3));
	}
	return WorldPosition(PositionOrigin == EPositionOrigin::CameraRelative ? EWorldPositionIncludedOffsets::WPT_CameraRelative : EWorldPositionIncludedOffsets::WPT_Default);
}

MIR::FValueRef FMaterialEmitter::ActorOrObjectPosition(EActorOrObjectPosition Mode, EPositionOrigin Origin)
{
	// Lightmass has no actor or object to read the position of.
	if (IsLightmassExport())
	{
		const bool bIsLWC = Origin == EPositionOrigin::Absolute && MaterialTranslation::IsLWCEnabled();
		return ConstantZero(bIsLWC ? MIR::FType::MakeDoubleVector(3) : MIR::FType::MakeFloatVector(3));
	}

	MIR::FValueRef Value = Extern<MaterialTranslation::Private::FActorAndObjectPositionExtern>({ Mode, Origin == EPositionOrigin::Absolute });
	if (Origin == EPositionOrigin::Absolute && !MaterialTranslation::IsLWCEnabled())
	{
		Value = CastToFloatKind(Value);
	}
	return Value;
}

MIR::FValueRef FMaterialEmitter::PixelNormalWS()
{
	// The pixel normal of a material bake is derived from the UV layout the mesh is flattened on, so use the vertex normal instead.
	if (IsMaterialExport())
	{
		return Builtin(MaterialBuiltins::VertexNormal);
	}

	static const FMaterialEmitter::FExternInlineDeclaration Decl{ .Type = MIR::FType::MakeFloatVector(3), .Flags = MIR::EExternFlags::Inline | MIR::EExternFlags::ZeroDifferentials | MIR::EExternFlags::Pure, .CodeHLSL = TEXT("Parameters.WorldNormal"), .GraphProperties = MIR::EGraphProperties::ReadsPixelNormal, .PrecisionFlags = MIR::EPrecisionFlags::HalfRequested };
	return Extern<FMaterialEmitter::FExternFromInlineDecl>(&Decl);
}

MIR::FValueRef FMaterialEmitter::ViewProperty(EMaterialExposedViewProperty Property, bool bInvProperty)
{
	check(Property < MEVP_MAX);

	const FMaterialExposedViewPropertyMeta& PropertyMeta = MaterialExternalCodeRegistry::Get().GetExternalViewPropertyCode(Property);
	const bool bHasCustomInverseCode = PropertyMeta.InvPropertyCode != nullptr;

	const MIR::FType PropertyType = TypeFromMaterialValue(PropertyMeta.Type);
	MIR::FValueRef Result = Extern<MaterialTranslation::Private::FViewPropertyExtern>({ &PropertyMeta, bInvProperty && bHasCustomInverseCode, PropertyType });

	// CastToNonLWCIfDisabled
	TOptional<MIR::FPrimitive> PrimitiveType = PropertyType.AsPrimitive();
	if (PrimitiveType && PrimitiveType->IsDouble() && !MaterialTranslation::IsLWCEnabled())
	{
		Result = CastToFloatKind(Result);
	}

	// Fall back to compute the property's inverse from PropertyCode, if no custom inverse.
	if (bInvProperty && !bHasCustomInverseCode)
	{
		Result = Divide(ConstantFloat(1.0f), Result);
	}

	return Result;
}

MIR::FValueRef FMaterialEmitter::SRGBColorToWorkingColorSpace(MIR::FValueRef Color)
{
	Color = CheckIsVector(Color, 3, 4);
	if (Color.IsNullOrPoison() || UE::Color::FColorSpace::GetWorking().IsSRGB())
	{
		return Color;
	}

	const UE::Color::FColorSpaceTransform& Transform = UE::Color::FColorSpaceTransform::GetSRGBToWorkingColorSpace();
	const MIR::FValueRef R = Dot(Color, ConstantFloat3({ (float)Transform.M[0][0], (float)Transform.M[1][0], (float)Transform.M[2][0] }));
	const MIR::FValueRef G = Dot(Color, ConstantFloat3({ (float)Transform.M[0][1], (float)Transform.M[1][1], (float)Transform.M[2][1] }));
	const MIR::FValueRef B = Dot(Color, ConstantFloat3({ (float)Transform.M[0][2], (float)Transform.M[1][2], (float)Transform.M[2][2] }));

	return Color->Type.IsVector(4) ? Vector4(R, G, B, Subscript(Color, 3)) : Vector3(R, G, B);
}

MIR::FValueRef FMaterialEmitter::HairAttributes(bool bTangentSpace)
{
	auto Read = [this](MIR::EExternSimpleType Type, const TCHAR* Code, MIR::FValueRef Argument = {})
	{
		return Argument ? Extern<MIR::FExternSimpleHLSL>({ Type, Code }, Argument) : Extern<MIR::FExternSimpleHLSL>({ Type, Code });
	};
	const MIR::FValueRef UV = Read(MIR::EExternSimpleType::Float2, TEXT("MaterialExpressionGetHairUV(Parameters)"));
	const MIR::FValueRef Dimensions = Read(MIR::EExternSimpleType::Float2, TEXT("MaterialExpressionGetHairDimensions(Parameters)"));
	const MIR::FValueRef Values[] =
	{
		Subscript(UV, 0),
		Subscript(UV, 1),
		Subscript(Dimensions, 0),
		Subscript(Dimensions, 1),
		Read(MIR::EExternSimpleType::Float1, TEXT("MaterialExpressionGetHairSeed(Parameters)")),
		Read(MIR::EExternSimpleType::Float3, TEXT("MaterialExpressionGetHairTangent(Parameters, $0)"), ConstantBool(bTangentSpace)),
		Read(MIR::EExternSimpleType::Float2, TEXT("MaterialExpressionGetHairRootUV(Parameters)")),
		Read(MIR::EExternSimpleType::Float3, TEXT("MaterialExpressionGetHairBaseColor(Parameters)")),
		Read(MIR::EExternSimpleType::Float1, TEXT("MaterialExpressionGetHairRoughness(Parameters)")),
		Read(MIR::EExternSimpleType::Float1, TEXT("MaterialExpressionGetHairDepth(Parameters)")),
		Read(MIR::EExternSimpleType::Float1, TEXT("MaterialExpressionGetHairCoverage(Parameters)")),
		Read(MIR::EExternSimpleType::Float4, TEXT("MaterialExpressionGetHairAuxilaryData(Parameters)")),
		Read(MIR::EExternSimpleType::Float2, TEXT("MaterialExpressionGetAtlasUVs(Parameters)")),
		Read(MIR::EExternSimpleType::Float1, TEXT("MaterialExpressionGetHairGroupIndex(Parameters)")),
		Read(MIR::EExternSimpleType::Float1, TEXT("MaterialExpressionGetHairAO(Parameters)")),
		Subscript(Read(MIR::EExternSimpleType::Float3, TEXT("MaterialExpressionGetHairClumpID(Parameters)")), 0),
	};
	return Aggregate(MaterialTranslation::GetHairAttributesAggregate(), {}, Values);
}

MIR::FValueRef FMaterialEmitter::HairColor(MIR::FValueRef Melanin, MIR::FValueRef Redness, MIR::FValueRef DyeColor)
{
	return Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float3, TEXT("MaterialExpressionGetHairColorFromMelanin($0, $1, $2)") },
		CastToFloat(Melanin, 1), CastToFloat(Redness, 1), CastToFloat(DyeColor, 3));
}

MIR::FValueRef FMaterialEmitter::PostVolumeUserFlagTest(MIR::FValueRef BitIndex)
{
	BitIndex = CastToInt(BitIndex, 1);
	if (BitIndex.IsNullOrPoison())
	{
		return BitIndex;
	}
	if (const TOptional<MIR::TInteger> Constant = BitIndex->TryGetConstantInteger(); Constant && *Constant < 0)
	{
		return Error(TEXT("Invalid constant bit index provided."));
	}
	return Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float1, TEXT("PostVolumeUserFlagTest($0)") }, BitIndex);
}

MIR::FValueRef FMaterialEmitter::MapARPassthroughCameraUV(MIR::FValueRef UV)
{
	UV = CastToFloat(UV, 2);
	if (UV.IsNullOrPoison())
	{
		return UV;
	}
	const MIR::FValueRef UVPair0 = Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float4, TEXT("ResolvedView.XRPassthroughCameraUVs[0]") });
	const MIR::FValueRef UVPair1 = Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float4, TEXT("ResolvedView.XRPassthroughCameraUVs[1]") });
	const MIR::FValueRef ULerp = Lerp(UVPair0, UVPair1, Subscript(UV, 0));
	return Lerp(Swizzle(ULerp, MIR::FSwizzleMask::XY()), Swizzle(ULerp, MIR::FSwizzleMask::ZW()), Subscript(UV, 1));
}

MIR::FValueRef FMaterialEmitter::SpeedTree(MIR::FValueRef Geometry, MIR::FValueRef Wind, MIR::FValueRef LOD, float BillboardThreshold, bool bUseExtraBend, MIR::FValueRef ExtraBend, bool bAccurateWindVelocities)
{
	if (GetMaterialInterface()->GetUsageByFlag(MATUSAGE_SkeletalMesh))
	{
		return Error(TEXT("SpeedTree node not currently supported for Skeletal Meshes, please disable usage flag."));
	}
	return Extern<MaterialTranslation::Private::FSpeedTreeExtern>({ bAccurateWindVelocities },
		CastToInt(Geometry, 1),
		CastToInt(Wind, 1),
		CastToInt(LOD, 1),
		ConstantFloat(BillboardThreshold),
		ConstantBool(bUseExtraBend),
		ExtraBend ? CastToVector(ExtraBend, 3) : ConstantFloat3({ 0.0f, 0.0f, 0.0f }));
}

MIR::FValueRef FMaterialEmitter::ShadingModel(EMaterialShadingModel Model)
{
	if ((uint32)Model >= MSM_NUM)
	{
		return Errorf(TEXT("Shading model %d is not one."), (int32)Model);
	}

	// A shading model the platform masks out falls back to the default lit one.
	if ((GetPlatformShadingModelsMask(GetShaderPlatform()) & (1u << (uint32)Model)) == 0)
	{
		MaterialTranslation::GetSubstrateTranslator().SetShadingModelOverriddenToDefaultLit(*this);
		Model = MSM_DefaultLit;
	}
	return Extern<MaterialTranslation::Private::FShadingModelExtern>({ Model });
}

ERHIFeatureLevel::Type FMaterialEmitter::GetFeatureLevelToCompile() const
{
	return MaterialTranslation::GetFeatureLevelToCompile(GetShaderPlatform(), GetFeatureLevel());
}

ERHIShadingPath::Type FMaterialEmitter::GetShadingPathToCompile() const
{
	return MaterialTranslation::GetShadingPathToCompile(GetShaderPlatform(), GetFeatureLevel());
}

MIR::FValueRef FMaterialEmitter::DistanceCullFade()
{
	// Bakes render the material fully faded in.
	if (IsMaterialExport() || IsLightmassExport())
	{
		return ConstantFloat(1.0f);
	}
	return Extern<MaterialTranslation::Private::FDistanceCullFadeExtern>({});
}

MIR::FValueRef FMaterialEmitter::DynamicParameter(int32 Index, const FVector4f& Default)
{
	if (Index < 0 || Index > 3)
	{
		return Errorf(TEXT("The index of a dynamic parameter is from 0 to 3, got %d."), Index);
	}
	return Extern<MaterialTranslation::Private::FDynamicParameterExtern>({ Default, static_cast<uint32>(Index) });
}

MIR::FValueRef FMaterialEmitter::GameTime()
{
	// Lightmass renders a single still frame.
	if (IsLightmassExport())
	{
		return ConstantFloat(0.0f);
	}

	MIR::FValueRef GameTime = Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float1, TEXT("View.<PREVFRAME>GameTime") });

	// Time needs precision proportional to the frame delta (~0.016s at 60 fps), which half loses after just a handful of
	// seconds of uptime.  See EPrecisionFlags::Unbounded for how this propagates and where it gets cancelled.
	GameTime->PrecisionFlags |= MIR::EPrecisionFlags::Unbounded;

	return GameTime;
}

MIR::FValueRef FMaterialEmitter::RealTime()
{
	// Same as game time, see GameTime().
	if (IsLightmassExport())
	{
		return ConstantFloat(0.0f);
	}

	MIR::FValueRef RealTime = Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float1, TEXT("View.<PREVFRAME>RealTime") });

	// Unbounded for the same reason as game time, see GameTime() above.
	RealTime->PrecisionFlags |= MIR::EPrecisionFlags::Unbounded;

	return RealTime;
}

MIR::FValueRef FMaterialEmitter::UnMirrored()
{
	return Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float1, TEXT("Parameters.UnMirrored") });
}

MIR::FValueRef FMaterialEmitter::StateFrameIndexMod8()
{
	return Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Int1, TEXT("int(View.StateFrameIndexMod8)") });
}

MIR::FValueRef FMaterialEmitter::GIReplaceState()
{
	return Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Bool1, MaterialTranslation::Private::GIReplaceStateHLSL });
}

MIR::FValueRef FMaterialEmitter::MainDirectionalLightIlluminance()
{
	return Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float3, TEXT("MaterialExpressionMainDirectionalLightIlluminance()") });
}

MIR::FValueRef FMaterialEmitter::MainDirectionalLightDirection()
{
	return Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float3, TEXT("MaterialExpressionMainDirectionalLightDirection()") });
}

MIR::FValueRef FMaterialEmitter::DecalDDX()
{
	return Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float2, TEXT("ComputeDecalDDX(Parameters)") });
}

MIR::FValueRef FMaterialEmitter::DecalDDY()
{
	return Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float2, TEXT("ComputeDecalDDY(Parameters)") });
}

MIR::FValueRef FMaterialEmitter::BlackBody(MIR::FValueRef Temperature)
{
	return Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float3, TEXT("MaterialExpressionBlackBody($0)") }, CastToFloat(Temperature, 1));
}

MIR::FValueRef FMaterialEmitter::Fresnel(MIR::FValueRef Normal, MIR::FValueRef Exponent, MIR::FValueRef BaseReflectFraction)
{
	// pow(1 - max(0, Normal-dot-CameraVector), Exponent) * (1 - BaseReflectFraction) + BaseReflectFraction
	MIR::FValueRef N = Normal ? Cast(Normal, MIR::FType::MakeFloatVector(3)) : PixelNormalWS();
	MIR::FValueRef NormalDotCamera = Max(ConstantFloat(0.f), Dot(N, Builtin(MaterialBuiltins::CameraVector)));

	// Manually clamp the base (matches the legacy ClampedPow) so non-normalized normals stay well-defined.
	MIR::FValueRef Base  = Max(Abs(Subtract(ConstantFloat(1.f), NormalDotCamera)), ConstantFloat(UE_KINDA_SMALL_NUMBER));
	MIR::FValueRef Scale = Multiply(Pow(Base, Exponent), Subtract(ConstantFloat(1.f), BaseReflectFraction));
	return Add(Scale, BaseReflectFraction);
}

MIR::FValueRef FMaterialEmitter::CustomPrimitiveDataFloat1(int32 Index, const UMaterialExpression* SourceExpression)
{
	// Compatibility mode: the legacy translator tests the expression's own Material, which is null for expressions
	// inside a material function, so custom primitive data used through a function compiles in UI materials.
	const bool bIsUIDomain = (IsCompatibilityMode() && SourceExpression)
		? (SourceExpression->Material && SourceExpression->Material->MaterialDomain == MD_UI)
		: (GetMaterialInterface()->GetMaterial()->MaterialDomain == MD_UI);
	if (bIsUIDomain)
	{
		return Error(TEXT("Custom Primitive Data cannot be usd in materials with the UI domain."));
	}

	if (Index < 0)
	{
		return Errorf(TEXT("Custom primitive data index %d is negative."), Index);
	}
	return Extern<MaterialTranslation::Private::FCustomPrimitiveExtern>({ Index });
}

MIR::FValueRef FMaterialEmitter::CustomPrimitiveDataFloat4(int32 Index, const UMaterialExpression* SourceExpression)
{
	return Vector4(
		CustomPrimitiveDataFloat1(Index + 0, SourceExpression),
		CustomPrimitiveDataFloat1(Index + 1, SourceExpression),
		CustomPrimitiveDataFloat1(Index + 2, SourceExpression),
		CustomPrimitiveDataFloat1(Index + 3, SourceExpression));
}

bool FMaterialEmitter::IsStaticSwitchBranchDynamic(FName ParameterName, bool bDynamicBranch) const
{
	if (bDynamicBranch)
	{
		return true;
	}

	// The material forces its own switches dynamic, not the ones of a material layer (see ApplyParameterOverrides).
	const UMaterial* Material = GetBaseMaterial();
	const FStaticParameterSet* StaticParameters = GetStaticParameterSet();
	if (!Material || !StaticParameters || Graph->IsInScopeOwningStaticParameters())
	{
		return false;
	}

	// The id's switches are the set's switches minus the forced-dynamic ones, so equal counts mean none is forced. Without
	// an id the override registry decides, and it forces nothing while no overrides exist.
	const FMaterialShaderMapId* ShaderMapId = GetShaderMapId();
	const bool bNoneForced = ShaderMapId
		? ShaderMapId->GetStaticSwitchParameters().Num() == StaticParameters->StaticSwitchParameters.Num()
		: !UMaterialStaticSwitchBranchOverrideRegistry::MayHaveOverrides();
	if (bNoneForced)
	{
		return false;
	}

	// Resolves the parameter owner the same way the static switch value lookup does.
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	const FMaterialParameterInfo ParameterInfo = MakeParameterInfo(ParameterName);
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
	const auto MatchesParameter = [&ParameterInfo](const FStaticSwitchParameter& Candidate) { return Candidate.ParameterInfo == ParameterInfo; };
	if (!StaticParameters->StaticSwitchParameters.ContainsByPredicate(MatchesParameter))
	{
		return false;
	}

	// The id was built on the game thread from the overrides in effect then, so deciding from it keeps the module matching
	// the id it is cached under even when an override changes during translation.
	if (ShaderMapId)
	{
		return !ShaderMapId->GetStaticSwitchParameters().ContainsByPredicate(MatchesParameter);
	}
	return Material->GetPartial<FMaterialBuildData>().IsStaticSwitchForcedDynamic(ParameterInfo.Name, GetShaderPlatform());
}

void FMaterialEmitter::ApplyParameterOverrides(FName ParameterName, FMaterialParameterMetadata& InOutMetadata) const
{
	// Function or layer overrides. An override without an asset keeps the default one; fonts take none (legacy parity).
	const FMaterialParameterValue DefaultValue = InOutMetadata.Value;
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	const FMaterialParameterInfo ParameterInfo = MakeParameterInfo(ParameterName);
	if (DefaultValue.Type != EMaterialParameterType::Font)
	{
		ApplySubgraphParameterOverride(ParameterName, InOutMetadata);
	}
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
	if (!GetParameterValueObject(InOutMetadata.Value) && GetParameterValueObject(DefaultValue))
	{
		InOutMetadata.Value = DefaultValue;
	}

	// A material layer is final: its own static parameters are the ones its code is identified by, so a material
	// parameter of the same name must not replace them.
	const FStaticParameterSet* StaticParameters = GetStaticParameterSet();
	if (!StaticParameters || Graph->IsInScopeOwningStaticParameters())
	{
		return;
	}

	switch (InOutMetadata.Value.Type)
	{
		case EMaterialParameterType::StaticSwitch:
			for (const FStaticSwitchParameter& Param : StaticParameters->GetRuntime().StaticSwitchParameters)
			{
				if (Param.ParameterInfo == ParameterInfo)
				{
					InOutMetadata.Value.Bool[0] = Param.Value;
					break;
				}
			}
			break;

		case EMaterialParameterType::StaticComponentMask:
			for (const FStaticComponentMaskParameter& Param : StaticParameters->EditorOnly.StaticComponentMaskParameters)
			{
				if (Param.ParameterInfo == ParameterInfo)
				{
					InOutMetadata.Value.Bool[0] = Param.R;
					InOutMetadata.Value.Bool[1] = Param.G;
					InOutMetadata.Value.Bool[2] = Param.B;
					InOutMetadata.Value.Bool[3] = Param.A;
					break;
				}
			}
			break;

		default:
			break;
	}
}

namespace MaterialTranslation
{

const FMaterialOutputInfo* FindOutputInfo(const MIR::FModule& InModule, const MIR::FInstruction* Output)
{
	const FMaterialOutputsData* OutputsData = InModule.UserData().Get<FMaterialOutputsData>();
	return OutputsData ? OutputsData->Infos.Find(Output) : nullptr;
}

TConstArrayView<FMaterialCustomOutputGroup> GetCustomOutputGroups(const MIR::FModule& InModule)
{
	const FMaterialOutputsData* OutputsData = InModule.UserData().Get<FMaterialOutputsData>();
	return OutputsData ? TConstArrayView<FMaterialCustomOutputGroup>(OutputsData->CustomOutputGroups) : TConstArrayView<FMaterialCustomOutputGroup>();
}

TConstArrayView<FMaterialCustomOutput> GetCustomOutputs(const MIR::FModule& InModule)
{
	const FMaterialOutputsData* OutputsData = InModule.UserData().Get<FMaterialOutputsData>();
	return OutputsData ? TConstArrayView<FMaterialCustomOutput>(OutputsData->CustomOutputs) : TConstArrayView<FMaterialCustomOutput>();
}

MIR::FType GetObjectType(EMaterialObject Kind)
{
	static const FMaterialObjectType Types[] =
	{
		FMaterialObjectType(TEXT("FParameterCollection")),
		FMaterialObjectType(TEXT("FMaterialCacheTag")),
		FMaterialObjectType(TEXT("FRuntimeVirtualTexture")),
		FMaterialObjectType(TEXT("FCurveAtlasRow")),
	};
	static_assert(UE_ARRAY_COUNT(Types) == static_cast<int32>(EMaterialObject::CurveAtlasRow) + 1);
	return MIR::FType::MakeUserType(&Types[static_cast<int32>(Kind)]);
}

const FMaterialObject* GetObject(MIR::FValueRef Value, EMaterialObject Kind)
{
	const Private::FMaterialObjectExtern* Definition = Value && Value->Type == GetObjectType(Kind) ? Value->AsExternDefinition<Private::FMaterialObjectExtern>() : nullptr;
	return Definition ? &Definition->Object : nullptr;
}

const MIR::FAggregate* GetMaterialAttributesAggregate(const MIR::FModule& Module)
{
	return FindMaterialAttributesAggregate(Module.UserData());
}

const MIR::FAggregate* GetHairAttributesAggregate()
{
	static MIR::FAggregateAttribute Attributes[] =
	{
		{ .Name = TEXT("U"), .Type = MIR::FType::MakeFloatScalar() },
		{ .Name = TEXT("V"), .Type = MIR::FType::MakeFloatScalar() },
		{ .Name = TEXT("Length"), .Type = MIR::FType::MakeFloatScalar() },
		{ .Name = TEXT("Radius"), .Type = MIR::FType::MakeFloatScalar() },
		{ .Name = TEXT("Seed"), .Type = MIR::FType::MakeFloatScalar() },
		{ .Name = TEXT("Tangent"), .Type = MIR::FType::MakeFloatVector(3) },
		{ .Name = TEXT("RootUV"), .Type = MIR::FType::MakeFloatVector(2) },
		{ .Name = TEXT("BaseColor"), .Type = MIR::FType::MakeFloatVector(3) },
		{ .Name = TEXT("Roughness"), .Type = MIR::FType::MakeFloatScalar() },
		{ .Name = TEXT("Depth"), .Type = MIR::FType::MakeFloatScalar() },
		{ .Name = TEXT("Coverage"), .Type = MIR::FType::MakeFloatScalar() },
		{ .Name = TEXT("AuxilaryData"), .Type = MIR::FType::MakeFloatVector(4) },
		{ .Name = TEXT("AtlasUVs"), .Type = MIR::FType::MakeFloatVector(2) },
		{ .Name = TEXT("GroupIndex"), .Type = MIR::FType::MakeFloatScalar() },
		{ .Name = TEXT("AO"), .Type = MIR::FType::MakeFloatScalar() },
		{ .Name = TEXT("ClumpID"), .Type = MIR::FType::MakeFloatScalar() },
	};
	static const MIR::FAggregate Aggregate = MIR::FAggregate::Declare(TEXT("FHairAttributes"), Attributes);
	return &Aggregate;
}

EMaterialValueType MaterialValueTypeFromMIRType(MIR::FType Type)
{
	using namespace MIR;
	if (IsSubstrateData(Type))
	{
		return MCT_Substrate;
	}
	if (Type.IsUserType())
	{
		return GetTextureKindTranslator().GetMaterialValueType(Type);
	}

	switch (Type.GetKind())
	{
		case ETypeKind::Void:					return MCT_VoidStatement;
		case ETypeKind::Texture2D:				return MCT_Texture2D;
		case ETypeKind::TextureCube:			return MCT_TextureCube;
		case ETypeKind::Texture2DArray:			return MCT_Texture2DArray;
		case ETypeKind::TextureCubeArray:		return MCT_TextureCubeArray;
		case ETypeKind::Texture3D:				return MCT_VolumeTexture;
		case ETypeKind::TextureExternal:		return MCT_TextureExternal;
		case ETypeKind::SparseVolumeTexture:	return MCT_SparseVolumeTexture;
		case ETypeKind::TextureCollection:		return MCT_TextureCollection;
		case ETypeKind::Aggregate:				return MCT_MaterialAttributes;
		case ETypeKind::Primitive:
		{
			const FPrimitive& P = Type.GetPrimitive();
			// Scalars and row vectors.
			if (P.NumRows == 1)
			{
				switch (P.ScalarKind)
				{
					case EScalarKind::Boolean:
						if (P.NumColumns == 1) { return MCT_Bool; }
						break;
					case EScalarKind::Integer:
						if (P.NumColumns == 1) { return MCT_UInt1; }
						if (P.NumColumns == 2) { return MCT_UInt2; }
						if (P.NumColumns == 3) { return MCT_UInt3; }
						if (P.NumColumns == 4) { return MCT_UInt4; }
						break;
					case EScalarKind::Float:
						if (P.NumColumns == 1) { return MCT_Float1; }
						if (P.NumColumns == 2) { return MCT_Float2; }
						if (P.NumColumns == 3) { return MCT_Float3; }
						if (P.NumColumns == 4) { return MCT_Float4; }
						break;
					case EScalarKind::Double:
						if (P.NumColumns == 1) { return MCT_LWCScalar; }
						if (P.NumColumns == 2) { return MCT_LWCVector2; }
						if (P.NumColumns == 3) { return MCT_LWCVector3; }
						if (P.NumColumns == 4) { return MCT_LWCVector4; }
						break;
				}
				break;
			}
			// Matrices.
			if (P.NumRows == 3 && P.NumColumns == 3 && P.ScalarKind == EScalarKind::Float) { return MCT_Float3x3; }
			if (P.NumRows == 4 && P.NumColumns == 4)
			{
				if (P.ScalarKind == EScalarKind::Float) { return MCT_Float4x4; }
				if (P.ScalarKind == EScalarKind::Double) { return MCT_LWCMatrix; }
			}
			break;
		}
		default:
			break;
	}
	return MCT_Unknown;
}

EMaterialValueType GetTextureMaterialValueType(const UObject* TextureObject)
{
	if (const UTexture* Texture = Cast<UTexture>(TextureObject))
	{
		return Texture->GetMaterialType();
	}
	return TextureObject ? GetTextureKindTranslator().GetMaterialValueType(TextureObject) : MCT_Unknown;
}

MIR::FValueRef GetTextureUniformValue(MIR::FValueRef Value)
{
	if (Value && IsTextureKindTexture(Value->Type))
	{
		return GetTextureKindTranslator().GetUniformValue(Value);
	}
	return Value;
}

UObject* GetTextureObject(MIR::FValueRef Value)
{
	MIR::FValueRef Uniform = GetTextureUniformValue(Value);
	return Uniform ? Uniform->GetTextureObject() : nullptr;
}

int32 GetTextureReferenceIndex(const MIR::FModule& Module, const MIR::FValue* Value)
{
	if (Value && IsTextureKindTexture(Value->Type))
	{
		return GetTextureKindTranslator().GetReferenceIndex(Module, Value);
	}
	UObject* TextureObject = Value ? Value->GetTextureObject() : nullptr;
	return TextureObject ? FMaterialModuleData::Get(Module).GetRootUniformTableData().FindTextureIndex(TextureObject) : INDEX_NONE;
}

} // namespace MaterialTranslation

#endif // WITH_EDITOR
