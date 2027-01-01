// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

/*=============================================================================
	MaterialExpression.cpp: The material expression base class, its comment and reroute base subclasses, and helpers.
=============================================================================*/

#include "Materials/MaterialExpression.h"

#include "Algo/Compare.h"
#include "MaterialShared.h"
#include "Materials/IMaterialBuildHost.h"
#include "Materials/Material.h"
#include "Materials/MaterialBuildLoadFixups.h"
#include "Materials/MaterialCookDeterminism.h"
#include "Materials/MaterialExpressionTranslation.h"
#include "Materials/MaterialFunction.h"
#include "Materials/MaterialFunctionInterface.h"
#include "Materials/SubstrateTranslatorDataInterface.h"
#include "ProfilingDebugging/LoadTimeTracker.h"
#include "UObject/Package.h"
#include "UObject/RenderingObjectVersion.h"
#include "UObject/UE5MainStreamObjectVersion.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(MaterialExpression)

#define LOCTEXT_NAMESPACE "MaterialExpression"

/** Parses a string into multiple lines, for use with tooltips. */
void ConvertToMultilineToolTip(const FString& InToolTip, const int32 TargetLineLength, TArray<FString>& OutToolTip)
{
	OutToolTip.Empty(1);
	TArray<FString> SourceLines;
	InToolTip.ParseIntoArrayLines(SourceLines, /*InCullEmpty = */false);

	for (const FString& SourceLine : SourceLines)
	{
		const int32 Len = SourceLine.Len();
		if (Len == 0)
		{
			OutToolTip.Add(SourceLine);
			continue;
		}

		int32 LineStart = 0;
		while (LineStart < Len)
		{
			int32 LineEnd = LineStart + TargetLineLength;
			if (LineEnd < Len)
			{
				// Extend to the next space (inclusive), or the end of the string
				while (LineEnd < Len && SourceLine[LineEnd] != TCHAR(' '))
				{
					++LineEnd;
				}
				if (LineEnd < Len)
				{
					++LineEnd;
				}
			}
			LineEnd = FMath::Min(LineEnd, Len);

			OutToolTip.Add(SourceLine.Mid(LineStart, LineEnd - LineStart));
			LineStart = LineEnd;
		}
	}
}

void GetMaterialValueTypeDescriptions(const uint32 MaterialValueType, TArray<FText>& OutDescriptions)
{
	return GetMaterialValueTypeDescriptions(static_cast<EMaterialValueType>(MaterialValueType), OutDescriptions);
}

void GetMaterialValueTypeDescriptions(const EMaterialValueType MaterialValueType, TArray<FText>& OutDescriptions)
{
	// Get exact float type if possible
	EMaterialValueType MaskedFloatType = static_cast<EMaterialValueType>(MaterialValueType & MCT_Float);
	if (MaskedFloatType)
	{
		switch (MaskedFloatType)
		{
			case MCT_Float:
			case MCT_Float1: OutDescriptions.Add(LOCTEXT("Float", "Float")); break;
			case MCT_Float2: OutDescriptions.Add(LOCTEXT("Float2", "Float 2")); break;
			case MCT_Float3: OutDescriptions.Add(LOCTEXT("Float3", "Float 3")); break;
			case MCT_Float4: OutDescriptions.Add(LOCTEXT("Float4", "Float 4")); break;
			default: break;
		}
	}

	// Get exact int type if possible
	EMaterialValueType MaskedUIntType = static_cast<EMaterialValueType>(MaterialValueType & MCT_UInt);
	if (MaskedUIntType)
	{
		switch (MaskedUIntType)
		{
			case MCT_UInt:
			case MCT_UInt1: OutDescriptions.Add(LOCTEXT("UInt", "UInt")); break;
			case MCT_UInt2: OutDescriptions.Add(LOCTEXT("UInt2", "UInt 2")); break;
			case MCT_UInt3: OutDescriptions.Add(LOCTEXT("UInt3", "UInt 3")); break;
			case MCT_UInt4: OutDescriptions.Add(LOCTEXT("UInt4", "UInt 4")); break;
			default: break;
		}
	}
	// Get exact texture type if possible
	EMaterialValueType MaskedTextureType = static_cast<EMaterialValueType>(MaterialValueType & MCT_Texture);
	if (MaskedTextureType)
	{
		switch (MaskedTextureType)
		{
			case MCT_Texture2D:
				OutDescriptions.Add(LOCTEXT("Texture2D", "Texture 2D"));
				break;
			case MCT_TextureCube:
				OutDescriptions.Add(LOCTEXT("TextureCube", "Texture Cube"));
				break;
			case MCT_Texture2DArray:
				OutDescriptions.Add(LOCTEXT("Texture2DArray", "Texture 2D Array"));
				break;
			case MCT_TextureCubeArray:
				OutDescriptions.Add(LOCTEXT("TextureCubeArray", "Texture Cube Array"));
				break;
			case MCT_VolumeTexture:
				OutDescriptions.Add(LOCTEXT("VolumeTexture", "Volume Texture"));
				break;
			case MCT_Texture:
				OutDescriptions.Add(LOCTEXT("Texture", "Texture"));
				break;
			default:
				break;
		}
	}

	if (MaterialValueType & MCT_StaticBool)
		OutDescriptions.Add(LOCTEXT("StaticBool", "Bool"));
	if (MaterialValueType & MCT_Bool)
		OutDescriptions.Add(LOCTEXT("Bool", "Bool"));
	if (MaterialValueType & MCT_MaterialAttributes)
		OutDescriptions.Add(LOCTEXT("MaterialAttributes", "Material Attributes"));
	if (MaterialValueType & MCT_ShadingModel)
		OutDescriptions.Add(LOCTEXT("ShadingModel", "Shading Model"));
	if (MaterialValueType & MCT_Substrate)
		OutDescriptions.Add(LOCTEXT("Substrate", "Substrate Material"));
	if (MaterialValueType & MCT_ToonProfileId)
		OutDescriptions.Add(LOCTEXT("ToonProfileId", "Toon Profile Id"));
	if (MaterialValueType & MCT_TextureCollection)
		OutDescriptions.Add(LOCTEXT("TextureCollection", "Texture Collection"));
	if (MaterialValueType & MCT_Unknown)
		OutDescriptions.Add(LOCTEXT("Unknown", "Unknown"));
}

bool CanConnectMaterialValueTypes(const uint32 InputType, const uint32 OutputType)
{
	return CanConnectMaterialValueTypes(static_cast<EMaterialValueType>(InputType), static_cast<EMaterialValueType>(OutputType));
}

bool CanConnectMaterialValueTypes(const EMaterialValueType InputType, const EMaterialValueType OutputType)
{
	if ((InputType & MCT_Execution) || (OutputType & MCT_Execution))
	{
		// exec pins can only connect to other exec pins
		return InputType == OutputType;
	}

	if (InputType & MCT_Unknown)
	{
		// can plug anything into unknown inputs
		return true;
	}
	if (OutputType & MCT_Unknown)
	{
		// TODO: Decide whether these should connect to everything
		// Usually means that inputs haven't been connected yet so makes workflow easier
		return true;
	}
	if (InputType & OutputType)
	{
		return true;
	}
	// Need to do more checks here to see whether types can be cast
	// just check if both are float for now
	if ((InputType & MCT_Numeric) && (OutputType & MCT_Numeric))
	{
		return true;
	}
	if (InputType == MCT_Bool && OutputType == MCT_StaticBool)
	{
		// StaticBool is allowed to connect to Bool (but not the other way around)
		return true;
	}
	return false;
}

UMaterialExpression::UMaterialExpression(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
#if WITH_EDITORONLY_DATA
	, SubgraphExpression(nullptr)
#endif // WITH_EDITORONLY_DATA
{
#if WITH_EDITORONLY_DATA
	Outputs.Add(FExpressionOutput(TEXT("")));

	bShowInputs = true;
	bShowOutputs = true;
	bCollapsed = true;
	bShowMaskColorsOnPin = true;
#endif // WITH_EDITORONLY_DATA

#if WITH_EDITOR
	// Iterate over the properties of derived expression struct, searching for properties of type FExpressionInput, and add them to the list of cached inputs.
	for (TFieldIterator<FStructProperty> InputIt(GetClass(), EFieldIteratorFlags::IncludeSuper, EFieldIteratorFlags::ExcludeDeprecated); InputIt; ++InputIt)
	{
		FStructProperty* StructProp = *InputIt;
		if (StructProp->Struct->GetFName() == NAME_ExpressionInput)
		{
			for (int32 ArrayIndex = 0; ArrayIndex < StructProp->ArrayDim; ArrayIndex++)
			{
				CachedInputs.Add(StructProp->ContainerPtrToValuePtr<FExpressionInput>(this, ArrayIndex));
			}
		}
	}
	CachedInputs.Shrink();

	// Initialize the input names from GetInputName())
	for (FExpressionInputIterator It{ this }; It; ++It)
	{
		It.Input->InputName = GetInputName(It.Index);
	}

	#endif
}

#if WITH_EDITORONLY_DATA
UObject* UMaterialExpression::GetAssetOwner() const
{
	return Function ? (UObject*)Function : (UObject*)Material;
}

FString UMaterialExpression::GetAssetPathName() const
{
	UObject* Asset = GetAssetOwner();
	return Asset ? Asset->GetPathName() : FString();
}
#endif // WITH_EDITORONLY_DATA

#if WITH_EDITOR

int32 UMaterialExpression::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return GetPartial<FMaterialExpressionTranslation>().Compile(Compiler, OutputIndex);
}

int32 UMaterialExpression::CompilePreview(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return GetPartial<FMaterialExpressionTranslation>().CompilePreview(Compiler, OutputIndex);
}

UMaterialExpression::FBuildParams UMaterialExpression::GetBuildParams() const
{
	return {};
}

void UMaterialExpression::Build(FMaterialEmitter& Emitter)
{
	GetPartial<FMaterialExpressionTranslation>().Build(Emitter);
}

FMaterialExpressionTranslation::~FMaterialExpressionTranslation() = default;

int32 FMaterialExpressionTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	const UMaterialExpression& Expression = GetOwner();
	if (Expression.GetClass()->HasMetaData("NewMaterialTranslator"))
	{
		UE::Materials::GetMaterialBuildHost().MaterialCompiler_Error(*Compiler, *FString::Printf(TEXT("Unsupported expression '%s'."), *Expression.GetName()));
	}
	return INDEX_NONE;
}

void FMaterialExpressionTranslation::Build(FMaterialEmitter& Emitter)
{
	UE::Materials::GetMaterialBuildHost().MaterialExpression_BuildUnsupported(GetOwner(), Emitter);
}

int32 FMaterialExpressionTranslation::CompilePreview(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return GetOwner().Compile(Compiler, OutputIndex);
}

void FMaterialExpressionTranslation::GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex)
{
}

FSubstrateOperator* FMaterialExpressionTranslation::SubstrateGenerateMaterialTopologyTree(FSubstrateTranslatorDataInterface& SubstrateTranslatorData, UMaterialExpression* Parent, int32 OutputIndex)
{
	const UMaterialExpression& Expression = GetOwner();
	SubstrateTranslatorData.Errorf(FString::Printf(TEXT("%s nodes type does not support generating/processing/flowing Substrate data.\nPlease reach out to your development team for implementation, if it is supported and can be implemented."), *Expression.GetClass()->GetName()));
	return nullptr;
}

EMaterialValueType UMaterialExpression::GetCompositeOutput(int32 OutputIndex)
{
	// Material attributes need to be tested first to work when plugged in main root node (to not return MCT_Substrate when Substrate mateiral is fed)
	if (IsResultMaterialAttributes(OutputIndex, {}))
	{
		return MCT_MaterialAttributes;
	}

	if (IsResultSubstrateMaterial(OutputIndex, {}))
	{
		return MCT_Substrate;
	}

	return MCT_Unknown;
}
#endif // WITH_EDITOR

void UMaterialExpression::Serialize(FStructuredArchive::FRecord Record)
{
	SCOPED_LOADTIMER(UMaterialExpression_Serialize);
	Super::Serialize(Record);

	FArchive& Archive = Record.GetUnderlyingArchive();

	Archive.UsingCustomVersion(FRenderingObjectVersion::GUID);
	Archive.UsingCustomVersion(FUE5MainStreamObjectVersion::GUID);

#if WITH_EDITOR
	const FPackageFileVersion UEVer = Archive.UEVer();
	const int32 RenderVer = Archive.CustomVer(FRenderingObjectVersion::GUID);
	const int32 UE5Ver = Archive.CustomVer(FUE5MainStreamObjectVersion::GUID);

	// Reorders the output index of every input connected to a Break Material Attributes node, for the pin order of the saved version.
	for (FExpressionInputIterator It{ this }; It; ++It)
	{
		UE::MaterialBuild::ReorderMaterialAttributeInput(It.Input, UEVer, RenderVer, UE5Ver);
	}
#endif // WITH_EDITOR
}

void UMaterialExpression::PostInitProperties()
{
	Super::PostInitProperties();

#if WITH_EDITORONLY_DATA
	if (!IsTemplate())
	{
		UpdateParameterGuid(false, false);
	
		UpdateMaterialExpressionGuid(false, false);
	}
#endif // WITH_EDITORONLY_DATA
}

void UMaterialExpression::PostLoad()
{
	SCOPED_LOADTIMER(UMaterialExpression_PostLoad);
	Super::PostLoad();

#if WITH_EDITORONLY_DATA
	if (!Material && GetOuter()->IsA(UMaterial::StaticClass()))
	{
		Material = CastChecked<UMaterial>(GetOuter());
	}

	if (!Function && GetOuter()->IsA(UMaterialFunction::StaticClass()))
	{
		Function = CastChecked<UMaterialFunction>(GetOuter());
	}

	UpdateParameterGuid(false, false);
	
	UpdateMaterialExpressionGuid(false, false);
#endif // WITH_EDITORONLY_DATA
}

void UMaterialExpression::PostDuplicate(bool bDuplicateForPIE)
{
	Super::PostDuplicate(bDuplicateForPIE);

	// We do not force a guid regen here because this function is used when the Material Editor makes a copy of a material to edit.
	// If we forced a GUID regen, it would cause all of the guids for a material to change everytime a material was edited.
#if WITH_EDITORONLY_DATA
	UpdateParameterGuid(false, true);
	UpdateMaterialExpressionGuid(false, true);
#endif // WITH_EDITORONLY_DATA
}

#if WITH_EDITOR

void UMaterialExpression::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);

	if (!GIsImportingT3D && !GIsTransacting && PropertyChangedEvent.ChangeType != EPropertyChangeType::Interactive )
	{
		FPropertyChangedEvent SubPropertyChangedEvent(nullptr, PropertyChangedEvent.ChangeType);

		// Don't recompile the outer material if we are in the middle of a transaction or interactively changing properties
		// as there may be many expressions in the transaction buffer and we would just be recompiling over and over again.
		if (Material && !(Material->bIsPreviewMaterial || Material->bIsFunctionPreviewMaterial))
		{
			Material->PreEditChange(nullptr);
			Material->PostEditChangeProperty(SubPropertyChangedEvent);
		}
		else if (Function)
		{
			Function->PreEditChange(nullptr);
			Function->PostEditChangeProperty(SubPropertyChangedEvent);
		}
	}

	UE::Materials::GetMaterialBuildHost().MaterialExpression_PostEditChangeProperty(*this, PropertyChangedEvent);
}

void UMaterialExpression::PostEditImport()
{
	Super::PostEditImport();

	UpdateParameterGuid(true, true);
}

bool UMaterialExpression::CanEditChange(const FProperty* InProperty) const
{
	bool bIsEditable = Super::CanEditChange(InProperty);
	if (bIsEditable && InProperty != nullptr)
	{
		// Automatically set property as non-editable if it has OverridingInputProperty metadata
		// pointing to an FExpressionInput property which is hooked up as an input.
		//
		// e.g. in the below snippet, meta=(OverridingInputProperty = "A") indicates that ConstA will
		// be overridden by an FExpressionInput property named 'A' if one is connected, and will thereby
		// be set as non-editable.
		//
		//	UPROPERTY(meta = (RequiredInput = "false", ToolTip = "Defaults to 'ConstA' if not specified"))
		//	FExpressionInput A;
		//
		//	UPROPERTY(EditAnywhere, Category = MaterialExpressionAdd, meta = (OverridingInputProperty = "A"))
		//	float ConstA;
		//

		static FName OverridingInputPropertyMetaData("OverridingInputProperty");

		if (InProperty->HasMetaData(OverridingInputPropertyMetaData))
		{
			const FString& OverridingPropertyName = InProperty->GetMetaData(OverridingInputPropertyMetaData);

			FStructProperty* StructProp = FindFProperty<FStructProperty>(GetClass(), *OverridingPropertyName);
			if (ensure(StructProp != nullptr))
			{
				static FName RequiredInputMetaData("RequiredInput");

				// Must be a single FExpressionInput member, not an array, and must be tagged with metadata RequiredInput="false"
				if (ensure(	StructProp->Struct->GetFName() == NAME_ExpressionInput &&
							StructProp->ArrayDim == 1 &&
							StructProp->HasMetaData(RequiredInputMetaData) &&
							!StructProp->GetBoolMetaData(RequiredInputMetaData)))
				{
					const FExpressionInput* Input = StructProp->ContainerPtrToValuePtr<FExpressionInput>(this);

					if (Input->Expression != nullptr && Input->GetTracedInput().Expression != nullptr)
					{
						bIsEditable = false;
					}
				}
			}
		}

		if (bIsEditable)
		{
			// If the property has EditCondition metadata, then whether it's editable depends on the other EditCondition property
			const FString EditConditionPropertyName = InProperty->GetMetaData(TEXT("EditCondition"));
			if (!EditConditionPropertyName.IsEmpty())
			{
				FBoolProperty* EditConditionProperty = FindFProperty<FBoolProperty>(GetClass(), *EditConditionPropertyName);
				if (EditConditionProperty)
				{
					bIsEditable = *EditConditionProperty->ContainerPtrToValuePtr<bool>(this);
				}
			}
		}
	}

	return bIsEditable;
}

TArray<FExpressionOutput>& UMaterialExpression::GetOutputs() 
{
	return Outputs;
}

TArrayView<FExpressionInput*> UMaterialExpression::GetInputsView()
{
	return CachedInputs;
}

int32 UMaterialExpression::CountInputs() const
{
	int32 Index = 0;
	while (const FExpressionInput* Input = GetInput(Index))
	{
		Index += 1;
	}
	return Index;
}

FExpressionInput* UMaterialExpression::GetInput(int32 InputIndex)
{
	return InputIndex < CachedInputs.Num() ? CachedInputs[InputIndex] : nullptr;
}

FName UMaterialExpression::GetInputName(int32 InputIndex) const
{
	int32 Index = 0;
	for (TFieldIterator<FStructProperty> InputIt(GetClass(), EFieldIteratorFlags::IncludeSuper, EFieldIteratorFlags::ExcludeDeprecated); InputIt; ++InputIt)
	{
		FStructProperty* StructProp = *InputIt;
		if (StructProp->Struct->GetFName() == NAME_ExpressionInput)
		{
			for (int32 ArrayIndex = 0; ArrayIndex < StructProp->ArrayDim; ArrayIndex++)
			{
				if (Index == InputIndex)
				{
					FExpressionInput const* Input = StructProp->ContainerPtrToValuePtr<FExpressionInput>(this, ArrayIndex);
		
					if (!Input->InputName.IsNone())
					{
						return Input->InputName;
					}
					else
					{
						FName StructName = StructProp->GetFName();

						if (StructProp->ArrayDim > 1)
						{
							StructName = *FString::Printf(TEXT("%s_%d"), *StructName.ToString(), ArrayIndex);
						}

						return StructName;
					}
				}
				Index++;
			}
		}
	}
	return NAME_None;
}

FText UMaterialExpression::GetCreationDescription() const
{
	return FText::GetEmpty();
}

FText UMaterialExpression::GetCreationName() const
{
	return FText::GetEmpty();
}

void UMaterialExpression::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	if (Desc.Len() > 0)
	{
		FString GraphNodeTitle;
		if (UE::Materials::GetMaterialBuildHost().MaterialExpression_GetGraphNodeTitle(*this, GraphNodeTitle))
		{
			GraphNodeTitle.ParseIntoArrayLines(OutToolTip, false);
		}

		TArray<FString> Multiline = TArray<FString>();
		Desc.ParseIntoArrayLines(Multiline, false);

		TArray<FString> CurrentLines = TArray<FString>();
		for (FString Line : Multiline)
		{
			if (Line.IsEmpty())
			{
				OutToolTip.Add(Line);
			}
			else
			{
				ConvertToMultilineToolTip(Line, 40, CurrentLines);
				OutToolTip.Append(CurrentLines);
			}
		}
	}
}

bool UMaterialExpression::IsInputConnectionRequired(int32 InputIndex) const
{
	int32 Index = 0;
	for( TFieldIterator<FStructProperty> InputIt(GetClass(), EFieldIteratorFlags::IncludeSuper,  EFieldIteratorFlags::ExcludeDeprecated) ; InputIt ; ++InputIt )
	{
		FStructProperty* StructProp = *InputIt;
		if( StructProp->Struct->GetFName() == NAME_ExpressionInput)
		{
			for (int32 ArrayIndex = 0; ArrayIndex < StructProp->ArrayDim; ArrayIndex++)
			{
				if( Index == InputIndex )
				{
					FExpressionInput const* Input = StructProp->ContainerPtrToValuePtr<FExpressionInput>(this, ArrayIndex);
					const TCHAR* MetaKey = TEXT("RequiredInput");

					if( StructProp->HasMetaData(MetaKey) )
					{
						return StructProp->GetBoolMetaData(MetaKey);
					}
				}
				Index++;
			}
		}
	}
	return true;
}

uint32 UMaterialExpression::GetInputType(int32 InputIndex)
{
	// different inputs should be defined by sub classed expressions
	return MCT_Float;
}

uint32 UMaterialExpression::GetOutputType(int32 OutputIndex)
{
	// different outputs should be defined by sub classed expressions 

	EMaterialValueType CompositeResultOutput = GetCompositeOutput(OutputIndex);
	if (CompositeResultOutput != MCT_Unknown)
	{
		return CompositeResultOutput;
	}

	TArray<FExpressionOutput>& CurrentOutputs = GetOutputs();
	if (!CurrentOutputs.IsValidIndex(OutputIndex))
	{
		return MCT_Unknown;
	}

	FExpressionOutput& Output = CurrentOutputs[OutputIndex];
	if (Output.Mask)
	{
		int32 MaskChannelCount = (Output.MaskR ? 1 : 0)
								+ (Output.MaskG ? 1 : 0)
								+ (Output.MaskB ? 1 : 0)
								+ (Output.MaskA ? 1 : 0);
		switch (MaskChannelCount)
		{
		case 1:
			return MCT_Float;
		case 2:
			return MCT_Float2;
		case 3:
			return MCT_Float3;
		case 4:
			return MCT_Float4;
		default:
			return MCT_Unknown;
		}
	}
	else
	{
		return MCT_Float;
	}
}

int32 UMaterialExpression::GetWidth() const
{
	return ME_STD_THUMBNAIL_SZ+(ME_STD_BORDER*2);
}


bool UMaterialExpression::UsesLeftGutter() const
{
	return 0;
}



bool UMaterialExpression::UsesRightGutter() const
{
	return 0;
}

void UMaterialExpression::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Expression"));
}

FText UMaterialExpression::GetConfigurationWarning() const
{
	return FText::GetEmpty();
}

FString UMaterialExpression::GetDescription() const
{
	// Combined captions sufficient for most expressions
	TArray<FString> Captions;
	GetCaption(Captions);

	// Guard against GetCaption() implementations not populating the array
	if (Captions.IsEmpty())
	{
		UMaterialExpression::GetCaption(Captions);
		check(!Captions.IsEmpty());
	}

	if (Captions.Num() > 1)
	{
		FString Result = Captions[0];
		for (int32 Index = 1; Index < Captions.Num(); ++Index)
		{
			Result += TEXT(" ");
			Result += Captions[Index];
		}

		return Result;
	}
	else
	{
		return Captions[0];
	}
}

void UMaterialExpression::GetConnectorToolTip(int32 InputIndex, int32 OutputIndex, TArray<FString>& OutToolTip)
{
	if (InputIndex != INDEX_NONE)
	{
		for( TFieldIterator<FStructProperty> InputIt(GetClass()) ; InputIt ; ++InputIt )
		{
			FStructProperty* StructProp = *InputIt;
			if( StructProp->Struct->GetFName() == NAME_ExpressionInput )
			{
				for (int32 ArrayIndex = 0; ArrayIndex < StructProp->ArrayDim; ArrayIndex++)
				{
					if (!InputIndex)
					{
						if (StructProp->HasMetaData(TEXT("tooltip")))
						{
							// Set the tooltip from the .h comments
							ConvertToMultilineToolTip(StructProp->GetToolTipText().ToString(), 40, OutToolTip);
						}
						return;
					}
					InputIndex--;
				}
			}
		}
	}
}

void UMaterialExpression::PreEditChange(FProperty* PropertyAboutToChange)
{
	// On every call: an undo or a direct call reaches the tracker only through the notification of a modified object, which is
	// sent once per object per frame.
	UE::Materials::GetMaterialBuildHost().AsyncCache_CancelForEdit(*this);

	Super::PreEditChange(PropertyAboutToChange);
}

bool UMaterialExpression::Modify( bool bAlwaysMarkDirty/*=true*/ )
{
	bNeedToUpdatePreview = true;
	
	return Super::Modify(bAlwaysMarkDirty);
}

bool UMaterialExpression::GetInnerParameter(const FGuid& Guid, FName* OutName, FMaterialParameterMetadata* OutMeta) const
{
	TArray<TPair<FName, FMaterialParameterMetadata>> InnerParameters;
	GetInnerParameters(InnerParameters);
	TPair<FName, FMaterialParameterMetadata>* InnerParameter = InnerParameters.FindByPredicate([&Guid](const TPair<FName, FMaterialParameterMetadata>& Candidate) { return Candidate.Value.ExpressionGuid == Guid; });
	if (!InnerParameter)
	{
		return false;
	}
	if (OutName)
	{
		*OutName = InnerParameter->Key;
	}
	if (OutMeta)
	{
		*OutMeta = MoveTemp(InnerParameter->Value);
	}
	return true;
}

void UMaterialExpression::AnalyzeCachedData(IMaterialCachedExpressionAnalysis& Analysis)
{
}

bool UMaterialExpression::MatchesSearchQuery( const TCHAR* SearchQuery )
{
	if (FCString::Stristr(SearchQuery, TEXT("NAME=")) != nullptr)
	{
		FString SearchString(SearchQuery);
		SearchString.RightInline(SearchString.Len() - 5, EAllowShrinking::No);
		return (GetName().Contains(SearchString) );
	}
	return Desc.Contains(SearchQuery);
}

bool UMaterialExpression::DeepSearchQuery(const TCHAR* SearchQuery, bool& bInOutEmbeddedViaNode)
{
	// Base implementation only name-matches; it deliberately leaves bInOutEmbeddedViaNode unchanged
	// (only function-call expressions set it during recursion).
	//Unlike the matches call above, we always want to check the expression names in a deep search.
	return GetName().Contains(SearchQuery) || MatchesSearchQuery(SearchQuery);
}

bool UMaterialExpression::IsExpressionConnected( FExpressionInput* Input, int32 OutputIndex )
{
	return Input->OutputIndex == OutputIndex && Input->Expression == this;
}

void UMaterialExpression::ConnectExpression( FExpressionInput* Input, int32 OutputIndex )
{
	if( Input && OutputIndex >= 0 && OutputIndex < Outputs.Num() )
	{
		FExpressionOutput& Output = Outputs[OutputIndex];
		Input->Expression = this;
		Input->OutputIndex = OutputIndex;
		Input->Mask = Output.Mask;
		Input->MaskR = Output.MaskR;
		Input->MaskG = Output.MaskG;
		Input->MaskB = Output.MaskB;
		Input->MaskA = Output.MaskA;
	}
}
#endif // WITH_EDITOR

#if WITH_EDITORONLY_DATA
void UMaterialExpression::UpdateMaterialExpressionGuid(bool bForceGeneration, bool bAllowMarkingPackageDirty)
{
	// If we are in the editor, and we don't have a valid GUID yet, generate one.
	if (GIsEditor && !IsRunningGame() && !GetPackage()->HasAnyPackageFlags(PKG_PlayInEditor))
	{
		FGuid& Guid = GetMaterialExpressionId();

		if (bForceGeneration || !Guid.IsValid())
		{
			Guid = CookDeterminism::NewGuid(GetPathName(), CookDeterminism::ESeed::Expression);

			if (bAllowMarkingPackageDirty)
			{
				MarkPackageDirty();
			}
		}
	}
}


void UMaterialExpression::UpdateParameterGuid(bool bForceGeneration, bool bAllowMarkingPackageDirty)
{
	if (bIsParameterExpression)
	{
		// If we are in the editor, and we don't have a valid GUID yet, generate one.
		if (GIsEditor && !IsRunningGame())
		{
			if (GetPackage()->HasAnyPackageFlags(PKG_PlayInEditor))
			{
				return;
			}

			FGuid& Guid = GetParameterExpressionId();

			if (bForceGeneration || !Guid.IsValid())
			{
				Guid = CookDeterminism::NewGuid(GetPathName(), CookDeterminism::ESeed::Parameter);

				if (bAllowMarkingPackageDirty)
				{
					MarkPackageDirty();
				}
			}
		}
	}
}

FGuid& UMaterialExpression::GetParameterExpressionId()
{
	checkf(!bIsParameterExpression, TEXT("Expressions with bIsParameterExpression==true must implement their own GetParameterExpressionId!"));
	static FGuid Dummy;
	return Dummy;
}

void UMaterialExpression::ValidateState()
{
}
#endif // WITH_EDITORONLY_DATA

#if WITH_EDITOR

bool UMaterialExpression::ShouldShowPreview() const
{
	return !bHidePreviewWindow && !bCollapsed;
}

bool UMaterialExpression::GetAllInputExpressions(TArray<UMaterialExpression*>& InputExpressions)
{
	// Make sure we don't end up in a loop
	if (!InputExpressions.Contains(this))
	{
		bool bFoundRepeat = false;
		InputExpressions.Add(this);

		for (FExpressionInputIterator It{ this }; It; ++It)
		{
			if (It->Expression && It->Expression->GetAllInputExpressions(InputExpressions))
			{
				bFoundRepeat = true;
			}
		}

		return bFoundRepeat;
	}
	else
	{
		return true;
	}
}

bool UMaterialExpression::CanRenameNode() const
{
	return false;
}

FString UMaterialExpression::GetEditableName() const
{
	// This function is only safe to call in a class that has implemented CanRenameNode() to return true
	check(false);
	return TEXT("");
}

void UMaterialExpression::SetEditableName(const FString& NewName)
{
	// This function is only safe to call in a class that has implemented CanRenameNode() to return true
	check(false);
}

EMaterialParameterType UMaterialExpression::GetParameterType() const
{
	FMaterialParameterMetadata Meta;
	if (GetParameterValue(Meta))
	{
		return Meta.Value.Type;
	}
	return EMaterialParameterType::None;
}

void UMaterialExpression::ValidateParameterName(const bool bAllowDuplicateName)
{
	// Incrementing the name is now handled in UMaterialExpressionParameter::ValidateParameterName
}

bool UMaterialExpression::HasClassAndNameCollision(UMaterialExpression* OtherExpression) const
{
	return GetClass() == OtherExpression->GetClass();
}


bool UMaterialExpression::IsUsingNewHLSLGenerator() const
{
	if (Material)
	{
		return Material->IsUsingNewHLSLGenerator();
	}
	if (Function)
	{
		return Function->IsUsingNewHLSLGenerator();
	}
	return false;
}

FSubstrateOperator* UMaterialExpression::SubstrateGenerateMaterialTopologyTree(class FMaterialCompiler* Compiler, class UMaterialExpression* Parent, int32 OutputIndex)
{
	// Deprecated so call the general version.
	return UE::Materials::GetMaterialBuildHost().MaterialExpression_SubstrateTopologyFromCompiler(*this, *Compiler, Parent, OutputIndex);
}

void UMaterialExpression::GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex)
{
	GetPartial<FMaterialExpressionTranslation>().GatherSubstrateMaterialInfo(SubstrateMaterialInfo, OutputIndex);
}

FSubstrateOperator* UMaterialExpression::SubstrateGenerateMaterialTopologyTree(struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, class UMaterialExpression* Parent, int32 OutputIndex)
{
	return GetPartial<FMaterialExpressionTranslation>().SubstrateGenerateMaterialTopologyTree(SubstrateTranslatorData, Parent, OutputIndex);
}

bool UMaterialExpression::IsAllowedIn(const UObject* MaterialOrFunction) const
{
	// Custom HLSL expressions are not allowed for client generated materials in certain UE editor configuration
	return UE::Materials::GetMaterialBuildHost().IsExpressionClassPermitted(*GetClass());
}

void UE::Materials::SendPostEditChangeProperty(UObject* Object, const FName& Name)
{
	FProperty* Property = FindFProperty<FProperty>(Object->GetClass(), Name);
	FPropertyChangedEvent Event(Property);
	Object->PostEditChangeProperty(Event);
}

bool UE::Materials::IsSameExpressionOutput(const FExpressionOutput& A, const FExpressionOutput& B)
{
	return A.OutputName.IsEqual(B.OutputName, ENameCase::CaseSensitive) && A.Mask == B.Mask && A.MaskR == B.MaskR && A.MaskG == B.MaskG && A.MaskB == B.MaskB && A.MaskA == B.MaskA;
}

void UE::Materials::SetExpressionOutputs(TArray<FExpressionOutput>& Outputs, TConstArrayView<FExpressionOutput> NewOutputs)
{
	if (!Algo::Compare(Outputs, NewOutputs, &UE::Materials::IsSameExpressionOutput))
	{
		Outputs.Reset(NewOutputs.Num());
		Outputs.Append(NewOutputs);
	}
}

EMaterialValueType UE::Materials::GetRealInputValueType(const FExpressionInput& Input)
{
	const FExpressionInput& TracedInput = Input.GetTracedInput();
	if (TracedInput.Expression)
	{
		if (TracedInput.Expression->IsResultMaterialAttributes(TracedInput.OutputIndex, {}))
		{
			return MCT_MaterialAttributes;
		}
		if (TracedInput.Expression->IsResultSubstrateMaterial(TracedInput.OutputIndex, {}))
		{
			return MCT_Substrate;
		}
		return TracedInput.Expression->GetOutputValueType(TracedInput.OutputIndex);
	}

	return MCT_Unknown;
}

#endif // WITH_EDITOR

#undef LOCTEXT_NAMESPACE
