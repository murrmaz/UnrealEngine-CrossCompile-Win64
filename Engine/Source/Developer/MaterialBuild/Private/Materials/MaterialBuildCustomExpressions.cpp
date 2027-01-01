// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The custom HLSL and vertex interpolator expression classes. Their legacy translation is in Engine, in overrides of
// FMaterialExpressionTranslation.

#if WITH_EDITOR

#include "MaterialCachedData.h"
#include "Materials/IMaterialBuildEngineHost.h"
#include "Materials/IMaterialCachedExpressionAnalysis.h"
#include "Materials/MaterialExpressionCustom.h"
#include "Materials/MaterialExpressionVertexInterpolator.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialModuleData.h"
#include "Materials/Translation/MaterialSceneTextureTranslation.h"
#include "MIR/MIREmitter.h"
#include "RenderAssetsLogs.h"
#include "UObject/NaniteResearchStreamObjectVersion.h"
#include "UObject/RenderingObjectVersion.h"
#include "UObject/UE5MainStreamObjectVersion.h"
#include "UObject/UnrealType.h"

using MIR::FValueRef;

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionCustom
///////////////////////////////////////////////////////////////////////////////
UMaterialExpressionCustom::UMaterialExpressionCustom(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Description = TEXT("Custom");
	Code = TEXT("// The below expression will get compiled\n// into the output of this node\nfloat3(1, 1, 1)");

	ShowCode = false;

	OutputType = CMOT_Float3;

	Inputs.Add(FCustomInput());
	Inputs[0].InputName = TEXT("");

	bCollapsed = false;
}

void UMaterialExpressionCustom::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(Description);
}

void UMaterialExpressionCustom::AnalyzeCachedData(IMaterialCachedExpressionAnalysis& Analysis)
{
	// A custom HLSL node with a MaterialAttributes output can write any attribute and its code
	// cannot be analyzed here, so conservatively treat every property as connected.
	bool bOutputsMaterialAttributes = (OutputType == CMOT_MaterialAttributes);
	for (int32 Idx = 0; !bOutputsMaterialAttributes && Idx < AdditionalOutputs.Num(); ++Idx)
	{
		const FCustomOutput& CustomOutput = AdditionalOutputs[Idx];
		bOutputsMaterialAttributes |= (CustomOutput.OutputType == CMOT_MaterialAttributes);
	}

	if (bOutputsMaterialAttributes)
	{
		FMaterialCachedExpressionData& Data = Analysis.GetData();
		for (int32 PropertyIndex = 0; PropertyIndex < MP_MAX; ++PropertyIndex)
		{
			Data.SetPropertyConnected((EMaterialProperty)PropertyIndex);
		}
	}
}

TArrayView<FExpressionInput*> UMaterialExpressionCustom::GetInputsView()
{
	CachedInputs.Empty();
	CachedInputs.Reserve(Inputs.Num());
	for( int32 i = 0; i < Inputs.Num(); i++ )
	{
		CachedInputs.Add(&Inputs[i].Input);
	}
	return CachedInputs;
}

FExpressionInput* UMaterialExpressionCustom::GetInput(int32 InputIndex)
{
	return Inputs.IsValidIndex(InputIndex) ? &Inputs[InputIndex].Input : nullptr;
}

FName UMaterialExpressionCustom::GetInputName(int32 InputIndex) const
{
	if( InputIndex < Inputs.Num() )
	{
		return Inputs[InputIndex].InputName;
	}
	return NAME_None;
}

void UMaterialExpressionCustom::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	// strip any spaces from input name
	FProperty* PropertyThatChanged = PropertyChangedEvent.Property;
	if( PropertyThatChanged && PropertyThatChanged->GetFName() == GET_MEMBER_NAME_CHECKED(FCustomInput, InputName))
	{
		for( FCustomInput& Input : Inputs )
		{
			FString InputName = Input.InputName.ToString();
			if (InputName.ReplaceInline(TEXT(" "),TEXT("")) > 0)
			{
				Input.InputName = *InputName;
			}
		}
	}

	RebuildOutputs();

	const FName PropertyName = PropertyChangedEvent.GetMemberPropertyName();
	if (PropertyName == GET_MEMBER_NAME_CHECKED(ThisClass, Inputs) ||
		PropertyName == GET_MEMBER_NAME_CHECKED(ThisClass, AdditionalOutputs))
	{
		UE::MaterialBuild::GetEngineHost().ReconstructExpressionGraphNode(*this);
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

void UMaterialExpressionCustom::RebuildOutputs()
{
	Outputs.Reset(AdditionalOutputs.Num() + 1);
	if (AdditionalOutputs.Num() == 0)
	{
		bShowOutputNameOnPin = false;
		Outputs.Add(FExpressionOutput(TEXT("")));
	}
	else
	{
		bShowOutputNameOnPin = true;
		Outputs.Add(FExpressionOutput(TEXT("return")));
		for (const FCustomOutput& CustomOutput : AdditionalOutputs)
		{
			if (!CustomOutput.OutputName.IsNone())
			{
				Outputs.Add(FExpressionOutput(CustomOutput.OutputName));
			}
		}
	}
}

EMaterialValueType UMaterialExpressionCustom::GetOutputValueType(int32 OutputIndex)
{
	ECustomMaterialOutputType Type = CMOT_MAX;
	if (OutputIndex == 0)
	{
		Type = OutputType;
	}
	else if (OutputIndex >= 1 && OutputIndex - 1 < AdditionalOutputs.Num())
	{
		Type = AdditionalOutputs[OutputIndex - 1].OutputType;
	}

	switch (Type)
	{
	case CMOT_Float1:
		return MCT_Float;
	case CMOT_Float2:
		return MCT_Float2;
	case CMOT_Float3:
		return MCT_Float3;
	case CMOT_Float4:
		return MCT_Float4;
	case CMOT_MaterialAttributes:
		return MCT_MaterialAttributes;
	default:
		return MCT_Unknown;
	}
}

bool UMaterialExpressionCustom::IsResultMaterialAttributes(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	return GetOutputValueType(OutputIndex) == MCT_MaterialAttributes;
}

void UMaterialExpressionCustom::GetIncludeFilePaths(TSet<FString>& OutIncludeFilePaths) const
{
	OutIncludeFilePaths.Append(IncludeFilePaths);
}

bool UMaterialExpressionCustom::HasPixelDiscard() const
{
	return ContainsClipInstruction == CMCI_Yes ||
		(ContainsClipInstruction == CMCI_Search && (Code.Contains(TEXT("clip("), ESearchCase::CaseSensitive) || Code.Contains(TEXT("discard"), ESearchCase::CaseSensitive)));
}

void UMaterialExpressionCustom::Serialize(FStructuredArchive::FRecord Record)
{
	Super::Serialize(Record);
	FArchive& UnderlyingArchive = Record.GetUnderlyingArchive();

	UnderlyingArchive.UsingCustomVersion(FRenderingObjectVersion::GUID);
	UnderlyingArchive.UsingCustomVersion(FUE5MainStreamObjectVersion::GUID);
	UnderlyingArchive.UsingCustomVersion(FNaniteResearchStreamObjectVersion::GUID);

	// Make a copy of the current code before we change it
	const FString PreFixUp = Code;

	bool bDidUpdate = false;

	if (UnderlyingArchive.UEVer() < VER_UE4_INSTANCED_STEREO_UNIFORM_UPDATE)
	{
		// Look for WorldPosition rename
		if (Code.ReplaceInline(TEXT("Parameters.WorldPosition"), TEXT("Parameters.AbsoluteWorldPosition"), ESearchCase::CaseSensitive) > 0) //DF_TODO
		{
			bDidUpdate = true;
		}
	}
	// Fix up uniform references that were moved from View to Frame as part of the instanced stereo implementation
	else if (UnderlyingArchive.UEVer() < VER_UE4_INSTANCED_STEREO_UNIFORM_REFACTOR)
	{
		// Uniform members that were moved from View to Frame
		static const FString UniformMembers[] = {
			FString("FieldOfViewWideAngles"),
			FString("PrevFieldOfViewWideAngles"),
			FString("ViewRectMin"),
			FString("ViewSizeAndInvSize"),
			FString("BufferSizeAndInvSize"),
			FString("ExposureScale"),
			FString("DiffuseOverrideParameter"),
			FString("SpecularOverrideParameter"),
			FString("NormalOverrideParameter"),
			FString("RoughnessOverrideParameter"),
			FString("PrevFrameGameTime"),
			FString("PrevFrameRealTime"),
			FString("OutOfBoundsMask"),
			FString("WorldCameraMovementSinceLastFrame"),
			FString("CullingSign"),
			FString("NearPlane"),
			FString("GameTime"),
			FString("RealTime"),
			FString("Random"),
			FString("FrameNumber"),
			FString("CameraCut"),
			FString("UseLightmaps"),
			FString("UnlitViewmodeMask"),
			FString("DirectionalLightColor"),
			FString("DirectionalLightDirection"),
			FString("DirectionalLightShadowTransition"),
			FString("DirectionalLightShadowSize"),
			FString("DirectionalLightScreenToShadow"),
			FString("DirectionalLightShadowDistances"),
			FString("UpperSkyColor"),
			FString("LowerSkyColor"),
			FString("TranslucencyLightingVolumeMin"),
			FString("TranslucencyLightingVolumeInvSize"),
			FString("TemporalAAParams"),
			FString("CircleDOFParams"),
			FString("DepthOfFieldFocalDistance"),
			FString("DepthOfFieldScale"),
			FString("DepthOfFieldFocalLength"),
			FString("DepthOfFieldFocalRegion"),
			FString("DepthOfFieldNearTransitionRegion"),
			FString("DepthOfFieldFarTransitionRegion"),
			FString("MotionBlurNormalizedToPixel"),
			FString("GeneralPurposeTweak"),
			FString("DemosaicVposOffset"),
			FString("IndirectLightingColorScale"),
			FString("HDR32bppEncodingMode"),
			FString("AtmosphericFogSunDirection"),
			FString("AtmosphericFogSunPower"),
			FString("AtmosphericFogPower"),
			FString("AtmosphericFogDensityScale"),
			FString("AtmosphericFogDensityOffset"),
			FString("AtmosphericFogGroundOffset"),
			FString("AtmosphericFogDistanceScale"),
			FString("AtmosphericFogAltitudeScale"),
			FString("AtmosphericFogHeightScaleRayleigh"),
			FString("AtmosphericFogStartDistance"),
			FString("AtmosphericFogDistanceOffset"),
			FString("AtmosphericFogSunDiscScale"),
			FString("AtmosphericFogRenderMask"),
			FString("AtmosphericFogInscatterAltitudeSampleNum"),
			FString("AtmosphericFogSunColor"),
			FString("AmbientCubemapTint"),
			FString("AmbientCubemapIntensity"),
			FString("RenderTargetSize"),
			FString("SkyLightParameters"),
			FString("SceneFString(TEXTureMinMax"),
			FString("SkyLightColor"),
			FString("SkyIrradianceEnvironmentMap"),
			FString("MobilePreviewMode"),
			FString("HMDEyePaddingOffset"),
			FString("DirectionalLightShadowFString(TEXTure"),
			FString("SamplerState"),
		};

		const FString ViewUniformName("View.");
		const FString FrameUniformName("Frame.");
		for (const FString& Member : UniformMembers)
		{
			const FString SearchString = FrameUniformName + Member;
			const FString ReplaceString = ViewUniformName + Member;
			if (Code.ReplaceInline(*SearchString, *ReplaceString, ESearchCase::CaseSensitive) > 0)
			{
				bDidUpdate = true;
			}
		}
	}

	if (UnderlyingArchive.CustomVer(FRenderingObjectVersion::GUID) < FRenderingObjectVersion::RemovedRenderTargetSize)
	{
		if (Code.ReplaceInline(TEXT("View.RenderTargetSize"), TEXT("View.BufferSizeAndInvSize.xy"), ESearchCase::CaseSensitive) > 0)
		{
			bDidUpdate = true;
		}
	}

	if (UnderlyingArchive.CustomVer(FNaniteResearchStreamObjectVersion::GUID) < FNaniteResearchStreamObjectVersion::LWCTypesInShaders)
	{
		static const TCHAR* UniformMembers[] =
		{
			TEXT("WorldToClip"),
			TEXT("ClipToWorld"),
			TEXT("ScreenToWorld"),
			TEXT("PrevClipToWorld"),
			TEXT("WorldCameraOrigin"),
			TEXT("WorldViewOrigin"),
			TEXT("PrevWorldCameraOrigin"),
			TEXT("PrevWorldViewOrigin"),
			TEXT("PreViewTranslation"),
			TEXT("PrevPreViewTranslation"),
		};

		for (const TCHAR* Member : UniformMembers)
		{
			const FString ViewSearchString = FString("View.") + Member;
			const FString ReplaceString = FString("DFDemote(ResolvedView.") + Member + FString(")");

			if (Code.ReplaceInline(*ViewSearchString, *ReplaceString, ESearchCase::CaseSensitive) > 0)
			{
				bDidUpdate = true;
			}
		}

		// We really want to replace all instances of 'View.Member' and 'ResolvedView.Member' with 'DFDemote(ResolvedView.Member)'
		// But since this is just dumb string processing and we're not really attempting to parse HLSL, replacing 'View.Member' will also match 'ResolvedVIEW.Member', and turn it into 'ResolvedDFDemote(ResolvedView.Member)'
		// So we just allow that to happen, and then fix up any instances of 'ResolvedDFDemote' here
		// This is admittedly pretty ugly...if this gets any worse probably need to just add a real HLSL parser here
		if (Code.ReplaceInline(TEXT("ResolvedDFDemote(ResolvedView."), TEXT("DFDemote(ResolvedView."), ESearchCase::CaseSensitive) > 0)
		{
			bDidUpdate = true;
		}

		static const TCHAR* GlobalExpressionsToReplace[] =
		{
			TEXT("GetPrimitiveData(Parameters).WorldToLocal"),
			TEXT("GetPrimitiveData(Parameters).LocalToWorld"),
			TEXT("GetPrimitiveData(Parameters.PrimitiveId).WorldToLocal"),
			TEXT("GetPrimitiveData(Parameters.PrimitiveId).LocalToWorld"),
			TEXT("Parameters.AbsoluteWorldPosition"),
		};
		static const TCHAR* GlobalExpressionsReplacement[] =
		{
			TEXT("GetWorldToLocal(Parameters)"),
			TEXT("GetLocalToWorld(Parameters)"),
			TEXT("GetWorldToLocal(Parameters)"),
			TEXT("GetLocalToWorld(Parameters)"),
			TEXT("GetWorldPosition(Parameters)"),
		};

		int NumGlobalExpressionsToReplace = sizeof(GlobalExpressionsToReplace)/sizeof(GlobalExpressionsToReplace[0]);
		for (int Index = 0; Index < NumGlobalExpressionsToReplace; Index++)
		{
			if (Code.ReplaceInline(GlobalExpressionsToReplace[Index], GlobalExpressionsReplacement[Index], ESearchCase::CaseSensitive) > 0)
			{
				bDidUpdate = true;
			}
		}

		static const TCHAR* GlobalExpressionsToDemote[] =
		{
			TEXT("GetWorldPosition(Parameters)"),
			TEXT("GetPrevWorldPosition(Parameters)"),
			TEXT("GetObjectWorldPosition(Parameters)"),
			TEXT("GetWorldToLocal(Parameters)"),
			TEXT("GetLocalToWorld(Parameters)")
		};

		for (const TCHAR* Expression : GlobalExpressionsToDemote)
		{
			const FString ReplaceString = FString::Printf(TEXT("WSDemote(%s)"), Expression);
			if (Code.ReplaceInline(Expression, *ReplaceString, ESearchCase::CaseSensitive) > 0)
			{
				bDidUpdate = true;
			}
		}
	}

	// If we made changes, copy the original into the description just in case
	if (bDidUpdate)
	{
		Desc += TEXT("\n*** Original source before expression upgrade ***\n");
		Desc += PreFixUp;
		UE_LOGF(LogMaterial, Log, "Uniform references updated for custom material expression %ls.", *Description);
	}
}

// Returns whether the character is an ASCII decimal digit.
// Deliberately not FChar::IsDigit, since shader pipeline works with ASCII only source.
static bool IsAsciiDigit(TCHAR Ch)
{
	return Ch >= TEXT('0') && Ch <= TEXT('9');
}

// Returns whether the character is an ASCII letter or digit.
static bool IsAsciiAlnum(TCHAR Ch)
{
	return IsAsciiDigit(Ch)
		|| (Ch >= TEXT('a') && Ch <= TEXT('z'))
		|| (Ch >= TEXT('A') && Ch <= TEXT('Z'));
}

// Takes a description user string and turns it into a valid C/HLSL identifier.
static FString DescriptionToIdentifier(FStringView Source)
{
	FString Out;
	Out.Reserve(Source.Len());
	// Append an underscore if the source starts by a digit
	if (!Source.IsEmpty() && IsAsciiDigit(Source[0]))
	{
		Out.AppendChar('_');
	}
	for (TCHAR Ch : Source)
	{
		Out.AppendChar(IsAsciiAlnum(Ch) ? Ch : '_');
	}
	return Out;
}

// Custom material output to MIR type conversion.
static MIR::FType CustomMaterialOutputTypeToMIR(FMaterialEmitter& Em, ECustomMaterialOutputType Type)
{
	switch (Type)
	{
		case CMOT_Float1: return MIR::FType::MakeFloatScalar();
		case CMOT_Float2: return MIR::FType::MakeFloatVector(2);
		case CMOT_Float3: return MIR::FType::MakeFloatVector(3);
		case CMOT_Float4: return MIR::FType::MakeFloatVector(4);
		case CMOT_MaterialAttributes: return Em.GetMaterialAttributesType();
		default: UE_MIR_UNREACHABLE();
	}
}

void UMaterialExpressionCustom::Build(FMaterialEmitter& Em)
{
	using MaterialTranslation::FCustomHLSLSceneTextureRef;

	// Convert the description to a valid HLSL identifier
	FString Name = DescriptionToIdentifier(Description);

	// Fixup scene texture identifiers, and scan for inline scene-texture helper calls. Each scanned ref becomes a
	// synthetic input-only param below so analyze sets NEEDS_SCENE_TEXTURES + UsedSceneTextures for it.
	TArray<int8> SceneTextureInfo;
	TArray<FCustomHLSLSceneTextureRef> ScannedSceneTextureRefs;
	FString FixedCode = MaterialTranslation::CustomExpressionSceneTextureInputFixup(this, *Code, SceneTextureInfo, ScannedSceneTextureRefs);

	// Sized to hold an argument for every input-only parameter (expression inputs + synthetic scene-texture refs)
	// plus every input-output parameter (additional outputs, declared "inout" and passed a zero argument below).
	MIR::TTemporaryArray<MIR::FValueRef> InputArgs { Inputs.Num() + ScannedSceneTextureRefs.Num() + AdditionalOutputs.Num() };

	// Prepare a description of the user-defined HLSL function for the emitter.
	MIR::FFunctionHLSLDesc FuncDesc;
	FuncDesc.Name = Name;
	FuncDesc.ReturnType = CustomMaterialOutputTypeToMIR(Em, OutputType);
	FuncDesc.bPure = bPure;
	FuncDesc.Code = FixedCode;
	if (FuncDesc.Code.IsEmpty())
	{
		FuncDesc.Code = Code;
	}
	FuncDesc.Preamble = Preamble;

	// Turn each expression input into an input-only parameter.
	for (int32 i = 0; i < Inputs.Num(); ++i)
	{
		FCustomInput const& Input = Inputs[i];

		if (Input.InputName.IsNone())
		{
			// Ignore this input parameters with "None" name.
			continue;
		}

		// Read the input argument
		InputArgs[FuncDesc.NumInputOnlyParams] = Em.CustomHLSLTextureInput(Em.Input(&Input.Input));
		UE_MIR_CHECK(Em, InputArgs[FuncDesc.NumInputOnlyParams]);

		// Compatibility mode: like legacy, a connected input with no value gives the node no value.
		if (!InputArgs[FuncDesc.NumInputOnlyParams])
		{
			return;
		}

		// Is this argument an unused scene texture sample?
		if (SceneTextureInfo.IsValidIndex(i) && SceneTextureInfo[i] == -1)
		{
			// If this parameter samples an unused scene texture, skip the parameter, but still
			// make sure the scene-texture sample is analyzed.
			InputArgs[FuncDesc.NumInputOnlyParams] = Em.Nop(InputArgs[FuncDesc.NumInputOnlyParams]);
		}

		// Declare an input-only parameter
		if (!FuncDesc.PushInputOnlyParameter(Input.InputName, InputArgs[FuncDesc.NumInputOnlyParams]->Type))
		{
			UE_MIR_ERROR(Em, TEXT("Too many input/output pins. Custom expressions can have at most %d combined."), MIR::MaxNumFunctionParameters);
		}
	}

	// Append an unused int param per scene texture the code reads, so the analysis marks it used.
	for (int32 i = 0; i < ScannedSceneTextureRefs.Num(); ++i)
	{
		InputArgs[FuncDesc.NumInputOnlyParams] = MaterialTranslation::EmitCustomHLSLSceneTextureUse(Em, ScannedSceneTextureRefs[i]);

		FName SyntheticName(*FString::Printf(TEXT("__MIR_SceneTextureRef_%d"), i));
		if (!FuncDesc.PushInputOnlyParameter(SyntheticName, InputArgs[FuncDesc.NumInputOnlyParams]->Type))
		{
			UE_MIR_ERROR(Em, TEXT("Too many input/output pins. Custom expressions can have at most %d combined."), MIR::MaxNumFunctionParameters);
		}
	}

	// Turn each expression additional output into an input-output parameter.  Declaring output parameters "inout"
	// and zero initializing their value lets custom HLSL code optionally leave some outputs unset without producing
	// uninitialized values, which will fail DXC validation.
	for (FCustomOutput const& AdditionalOutput : AdditionalOutputs)
	{
		// Ignore output parameters with "None" name.
		if (AdditionalOutput.OutputName.IsNone())
		{
			continue;
		}

		const MIR::FType OutputParamType = CustomMaterialOutputTypeToMIR(Em, AdditionalOutput.OutputType);

		// The argument slot for this input-output parameter (the input-only parameters precede it).
		const uint32 ArgIndex = FuncDesc.NumInputOnlyParams + FuncDesc.NumInputOutputParams;

		if (!FuncDesc.PushInputOutputParameter(AdditionalOutput.OutputName, OutputParamType))
		{
			UE_MIR_ERROR(Em, TEXT("Too many input/output pins. Custom expressions can have at most %d combined."), MIR::MaxNumFunctionParameters);
		}

		// Zero initialize the incoming argument value.
		InputArgs[ArgIndex] = Em.ConstantDefault(OutputParamType);
	}

	// Generate the array of additional defines
	MIR::TTemporaryArray<MIR::FFunctionHLSLDefine> Defines{ AdditionalDefines.Num() };
	for (int32 i = 0; i < AdditionalDefines.Num(); ++i)
	{
		if (AdditionalDefines[i].DefineName.IsEmpty())
		{
			UE_MIR_ERROR(Em, TEXT("Define with index '%d' has no valid name."), i);
		}

		if (AdditionalDefines[i].DefineValue.IsEmpty())
		{
			UE_MIR_ERROR(Em, TEXT("Define with index '%d' has no valid value."), i);
		}

		Defines[i] = { AdditionalDefines[i].DefineName, AdditionalDefines[i].DefineValue };
	}
	FuncDesc.Defines = Defines;

	// Generate the array of additional includes
	MIR::TTemporaryArray<FStringView> Includes{ IncludeFilePaths.Num() };
	for (int32 i = 0; i < IncludeFilePaths.Num(); ++i)
	{
		if (IncludeFilePaths[i].IsEmpty())
		{
			UE_MIR_ERROR(Em, TEXT("Include with index '%d' has no valid value."), i);
		}

		Includes[i] = IncludeFilePaths[i];
	}

	FuncDesc.Includes = Includes;

	// A discard in the code needs the same handling as an opacity mask.
	if (HasPixelDiscard())
	{
		FMaterialModuleData::Get(Em.GetModule()).CompilationOutput.bUsesCustomHLSLPixelDiscard = true;
	}

	// Declare the HLSL function with the description we generated
	MIR::FFunction* Func = Em.FunctionHLSL(FuncDesc);

	// Pass arguments for every input parameter: the input-only parameters followed by the input-output parameters
	// (the latter carrying the zero-initialized incoming values prepared above).
	FValueRef Call = Em.Call(Func, { InputArgs.GetData(), (int32)Func->NumInputAndOutputParams });

	// Output the call return value through the first output pin
	Em.Output(0, Call);

	// Output the additional outputs through subsequent output pins
	for (uint32 i = 0; i < Func->GetNumOutputParameters(); ++i)
	{
		Em.Output(i + 1, Em.CallParameterOutput(Call, i));
	}
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionVertexInterpolator
///////////////////////////////////////////////////////////////////////////////
UMaterialExpressionVertexInterpolator::UMaterialExpressionVertexInterpolator(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("PS"), 0, 0, 0, 0, 0));
	bShowOutputNameOnPin = true;

	InterpolatorIndex = INDEX_NONE;
	InterpolatedType = MCT_Unknown;
	InterpolatorOffset = INDEX_NONE;
}

void UMaterialExpressionVertexInterpolator::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString("VertexInterpolator"));
}

void UMaterialExpressionVertexInterpolator::AnalyzeCachedData(IMaterialCachedExpressionAnalysis& Analysis)
{
	Analysis.GetData().bHasVertexInterpolator = true;
}

FExpressionInput* UMaterialExpressionVertexInterpolator::GetInput(int32 InputIndex)
{
	return InputIndex == 0 ? &Input : nullptr;
}

EMaterialValueType UMaterialExpressionVertexInterpolator::GetInputValueType(int32 InputIndex)
{
	// New HLSL generator allows struct interpolators
	return IsUsingNewHLSLGenerator() ? MCT_Unknown : MCT_Float4;
}

EMaterialValueType UMaterialExpressionVertexInterpolator::GetOutputValueType(int32 OutputIndex)
{
	return IsUsingNewHLSLGenerator() ? MCT_Unknown : UMaterialExpression::GetOutputValueType(OutputIndex);
}

void UMaterialExpressionVertexInterpolator::Build(FMaterialEmitter& Em)
{
	Em.Output(0, Em.VertexInterpolator(Em.Input(&Input)));
}

#endif // WITH_EDITOR
