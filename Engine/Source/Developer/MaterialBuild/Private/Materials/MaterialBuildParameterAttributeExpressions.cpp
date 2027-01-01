// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The parameter, color ramp and Get/SetMaterialAttributes expression classes. Their legacy translation is in Engine, in overrides of
// FMaterialExpressionTranslation.

#if WITH_EDITOR

#include "Curves/ColorRampPresets.h"
#include "Curves/CurveLinearColor.h"
#include "Curves/CurveLinearColorAtlas.h"
#include "Hash/xxhash.h"
#include "MaterialCachedData.h"
#include "MaterialShared.h"
#include "Materials/IMaterialBuildEngineHost.h"
#include "Materials/IMaterialCachedExpressionAnalysis.h"
#include "Materials/Material.h"
#include "Materials/MaterialAggregate.h"
#include "Materials/MaterialAttributeDefinitions.h"
#include "Materials/MaterialAttributesAggregate.h"
#include "Materials/MaterialEditorBuildData.h"
#include "Materials/MaterialExpressionChannelMaskParameter.h"
#include "Materials/MaterialExpressionColorRamp.h"
#include "Materials/MaterialExpressionCurveAtlasRowParameter.h"
#include "Materials/MaterialExpressionDoubleVectorParameter.h"
#include "Materials/MaterialExpressionDynamicParameter.h"
#include "Materials/MaterialExpressionGetMaterialAttributes.h"
#include "Materials/MaterialExpressionPinRemap.h"
#include "Materials/MaterialExpressionSetMaterialAttributes.h"
#include "Materials/MaterialFunction.h"
#include "Materials/Translation/MaterialCompatibility.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialExpressionHelpers.h"
#include "Shader/ShaderTypes.h"

using MIR::FValueRef;
using MaterialTranslation::BuildParameterValue;

UMaterialExpressionDoubleVectorParameter::UMaterialExpressionDoubleVectorParameter(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
#if WITH_EDITORONLY_DATA
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("XYZ"), 1, 1, 1, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT("X"), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("Y"), 1, 0, 1, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("Z"), 1, 0, 0, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT("W"), 1, 0, 0, 0, 1));
#endif // WITH_EDITORONLY_DATA
}

void UMaterialExpressionDoubleVectorParameter::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString::Printf(
		TEXT("Param (%.3g,%.3g,%.3g,%.3g)"),
		DefaultValue.X,
		DefaultValue.Y,
		DefaultValue.Z,
		DefaultValue.W));
	OutCaptions.Add(FString::Printf(TEXT("'%s'"), *ParameterName.ToString()));
}

bool UMaterialExpressionDoubleVectorParameter::SetParameterValue(FName InParameterName, FVector4d InValue, EMaterialExpressionSetParameterValueFlags Flags)
{
	if (InParameterName == ParameterName)
	{
		if (DefaultValue != InValue)
		{
			DefaultValue = InValue;
			if (EnumHasAnyFlags(Flags, EMaterialExpressionSetParameterValueFlags::SendPostEditChangeProperty))
			{
				UE::Materials::SendPostEditChangeProperty(this, GET_MEMBER_NAME_STRING_CHECKED(ThisClass, DefaultValue));
			}
		}
		return true;
	}
	return false;
}

void UMaterialExpressionDoubleVectorParameter::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	if (PropertyChangedEvent.GetMemberPropertyName() == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, DefaultValue))
	{
		// Callback into the editor
		UE::MaterialBuild::GetEngineHost().OnNumericParameterDefaultChanged(*this, EMaterialParameterType::DoubleVector, ParameterName, DefaultValue);
	}
	Super::PostEditChangeProperty(PropertyChangedEvent);
}

void UMaterialExpressionDoubleVectorParameter::Build(FMaterialEmitter& Em)
{
	FValueRef Value = BuildParameterValue(Em, this);
	Em.Output(0, Em.Cast(Value, MIR::FType::MakeDoubleVector(3)));
	Em.Output(1, Em.Subscript(Value, 0));
	Em.Output(2, Em.Subscript(Value, 1));
	Em.Output(3, Em.Subscript(Value, 2));
	Em.Output(4, Em.Subscript(Value, 3));
}

static const TCHAR* GetChannelMaskParameterName(TEnumAsByte<EChannelMaskParameterColor::Type> InMaskChannel)
{
	const TCHAR* Output = nullptr;
	switch (InMaskChannel)
	{
	case EChannelMaskParameterColor::Red:
		Output = TEXT("Red"); break;
	case EChannelMaskParameterColor::Green:
		Output = TEXT("Green"); break;
	case EChannelMaskParameterColor::Blue:
		Output = TEXT("Blue"); break;
	case EChannelMaskParameterColor::Alpha:
		Output = TEXT("Alpha"); break;
	default:
		checkf(false, TEXT("Invalid MaskChannel %d"), EnumToUnderlyingType(InMaskChannel)); break;
	}

	return Output;
}

UMaterialExpressionChannelMaskParameter::UMaterialExpressionChannelMaskParameter(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
#if WITH_EDITORONLY_DATA
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 1, 0, 0, 0));
	bShowMaskColorsOnPin = false;
#endif

	// Default mask to red channel
	DefaultValue = FLinearColor(1.0f, 0.0f, 0.0f, 0.0f);
}

bool UMaterialExpressionChannelMaskParameter::SetParameterValue(FName InParameterName, FLinearColor InValue, EMaterialExpressionSetParameterValueFlags Flags)
{
	if (InParameterName == ParameterName)
	{
		if (DefaultValue != InValue)
		{
			// Update value
			DefaultValue = InValue;

			// Update enum
			if (DefaultValue.R > 0.0f)
			{
				MaskChannel = EChannelMaskParameterColor::Red;
			}
			else if (DefaultValue.G > 0.0f)
			{
				MaskChannel = EChannelMaskParameterColor::Green;
			}
			else if (DefaultValue.B > 0.0f)
			{
				MaskChannel = EChannelMaskParameterColor::Blue;
			}
			else
			{
				MaskChannel = EChannelMaskParameterColor::Alpha;
			}

			if (EnumHasAnyFlags(Flags, EMaterialExpressionSetParameterValueFlags::SendPostEditChangeProperty))
			{
				UE::Materials::SendPostEditChangeProperty(this, GET_MEMBER_NAME_STRING_CHECKED(ThisClass, DefaultValue));
				UE::Materials::SendPostEditChangeProperty(this, GET_MEMBER_NAME_STRING_CHECKED(ThisClass, MaskChannel));
			}
		}

		return true;
	}

	return false;
}

void UMaterialExpressionChannelMaskParameter::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	const FName PropertyName = PropertyChangedEvent.GetMemberPropertyName();

	if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, MaskChannel))
	{
		// Update internal value
		switch (MaskChannel)
		{
		case EChannelMaskParameterColor::Red:
			DefaultValue = FLinearColor(1.0f, 0.0f, 0.0f, 0.0f); break;
		case EChannelMaskParameterColor::Green:
			DefaultValue = FLinearColor(0.0f, 1.0f, 0.0f, 0.0f); break;
		case EChannelMaskParameterColor::Blue:
			DefaultValue = FLinearColor(0.0f, 0.0f, 1.0f, 0.0f); break;
		default:
			DefaultValue = FLinearColor(0.0f, 0.0f, 0.0f, 1.0f); break;
		}

		UE::MaterialBuild::GetEngineHost().OnNumericParameterDefaultChanged(*this, EMaterialParameterType::Vector, ParameterName, DefaultValue);
	}
	else if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, DefaultValue))
	{
		// If the vector parameter was updated, the enum needs to match and we assert the values are valid
		if (DefaultValue.R > 0.0f)
		{
			MaskChannel = EChannelMaskParameterColor::Red;
			DefaultValue = FLinearColor(1.0f, 0.0f, 0.0f, 0.0f);
		}
		else if (DefaultValue.G > 0.0f)
		{
			MaskChannel = EChannelMaskParameterColor::Green;
			DefaultValue = FLinearColor(0.0f, 1.0f, 0.0f, 0.0f);
		}
		else if (DefaultValue.B > 0.0f)
		{
			MaskChannel = EChannelMaskParameterColor::Blue;
			DefaultValue = FLinearColor(0.0f, 0.0f, 1.0f, 0.0f);
		}
		else
		{
			MaskChannel = EChannelMaskParameterColor::Alpha;
			DefaultValue = FLinearColor(0.0f, 0.0f, 0.0f, 1.0f);
		}
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

void UMaterialExpressionChannelMaskParameter::GetCaption(TArray<FString>& OutCaptions) const
{
	const TCHAR* MaskName = GetChannelMaskParameterName(MaskChannel);
	OutCaptions.Add(MaskName);
	OutCaptions.Add(FString::Printf(TEXT("'%s'"), *ParameterName.ToString()));
}

void UMaterialExpressionChannelMaskParameter::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	const TCHAR* MaskName = GetChannelMaskParameterName(MaskChannel);
	OutToolTip.Add(TEXT("Outputs the selected channel."));
	OutToolTip.Add(TEXT("Note: This does NOT create new permutations."));
	OutToolTip.Add(FString::Printf(TEXT("Current output: %s "), MaskName));
}

void UMaterialExpressionChannelMaskParameter::Build(FMaterialEmitter& Em)
{
	FValueRef Value = BuildParameterValue(Em, this);
	Em.Output(0, Em.Dot(Em.CastToFloat(Em.Input(&Input), 4), Value));
}

static constexpr int32 DynamicParameterNameCount = 4;

static FString GetDefaultDynamicParameterName(int32 Index)
{
	return FString::Printf(TEXT("Param%d"), Index + 1);
}

// ParamNames is editfixedsize, but that only binds the details panel: scripts and property access can still resize it.
static void NormalizeDynamicParameterNames(TArray<FString>& ParamNames)
{
	ParamNames.SetNum(DynamicParameterNameCount);
	for (int32 Index = 0; Index < DynamicParameterNameCount; ++Index)
	{
		if (ParamNames[Index].IsEmpty())
		{
			ParamNames[Index] = GetDefaultDynamicParameterName(Index);
		}
	}
}

UMaterialExpressionDynamicParameter::UMaterialExpressionDynamicParameter(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bShowOutputNameOnPin = true;
	bHidePreviewWindow = true;

	NormalizeDynamicParameterNames(ParamNames);

	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 0, 1, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 0, 0, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 0, 0, 0, 1));
	Outputs.Add(FExpressionOutput(TEXT("RGB"), 1, 1, 1, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT("RGBA"), 1, 1, 1, 1, 1));
}

TArray<FExpressionOutput>& UMaterialExpressionDynamicParameter::GetOutputs()
{
	// Python attribute writes can resize ParamNames without a PostEditChangeProperty, so don't assume it was normalized.
	for (int32 Index = 0; Index < DynamicParameterNameCount; ++Index)
	{
		const bool bHasName = ParamNames.IsValidIndex(Index) && !ParamNames[Index].IsEmpty();
		const FName OutputName = bHasName ? FName(*ParamNames[Index]) : FName(*GetDefaultDynamicParameterName(Index));
		if (!Outputs[Index].OutputName.IsEqual(OutputName, ENameCase::CaseSensitive))
		{
			Outputs[Index].OutputName = OutputName;
		}
	}
	return Outputs;
}

int32 UMaterialExpressionDynamicParameter::GetWidth() const
{
	return ME_STD_THUMBNAIL_SZ+(ME_STD_BORDER*2);
}

void UMaterialExpressionDynamicParameter::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Dynamic Parameter"));
}

void UMaterialExpressionDynamicParameter::AnalyzeCachedData(IMaterialCachedExpressionAnalysis& Analysis)
{
	FMaterialCachedExpressionData& Data = Analysis.GetData();
	Data.DynamicParameterNames.Empty(ParamNames.Num());
	for (const FString& Name : ParamNames)
	{
		Data.DynamicParameterNames.Add(*Name);
	}
}

bool UMaterialExpressionDynamicParameter::MatchesSearchQuery( const TCHAR* SearchQuery )
{
	for( int32 Index=0;Index<ParamNames.Num();Index++ )
	{
		if( ParamNames[Index].Contains(SearchQuery) )
		{
			return true;
		}
	}

	return Super::MatchesSearchQuery(SearchQuery);
}

void UMaterialExpressionDynamicParameter::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);

	if (PropertyChangedEvent.GetMemberPropertyName() == GET_MEMBER_NAME_CHECKED(ThisClass, ParamNames))
	{
		NormalizeDynamicParameterNames(ParamNames);

		// Output names are only refreshed by GetOutputs, and lookups by name (e.g. MaterialEditingLibrary) read Outputs directly.
		GetOutputs();

		UE::MaterialBuild::GetEngineHost().ReconstructExpressionGraphNode(*this);
	}
}

void UMaterialExpressionDynamicParameter::PostLoad()
{
	Super::PostLoad();

	NormalizeDynamicParameterNames(ParamNames);

	// An expression can be saved with output names that differ from ParamNames, when the names were set without an
	// edit notification. Loading brings them up to date, so the first translations to read them do not write them.
	GetOutputs();

	if (GetLinkerUEVersion() < VER_UE4_DYNAMIC_PARAMETER_DEFAULT_VALUE)
	{
		DefaultValue = FLinearColor::Black;//Old data should default to 0.0f;
	}
}

void UMaterialExpressionDynamicParameter::UpdateDynamicParameterProperties()
{
	check(Material);
	for (UMaterialExpression* Expression : Material->GetPartial<FMaterialBuildData>().GetExpressions())
	{
		const UMaterialExpressionDynamicParameter* DynParam = Cast<UMaterialExpressionDynamicParameter>(Expression);
		if (CopyDynamicParameterProperties(DynParam))
		{
			break;
		}
	}
}

bool UMaterialExpressionDynamicParameter::CopyDynamicParameterProperties(const UMaterialExpressionDynamicParameter* FromParam)
{
	if (FromParam && (FromParam != this) && ParameterIndex == FromParam->ParameterIndex)
	{
		ParamNames = FromParam->ParamNames;
		NormalizeDynamicParameterNames(ParamNames);
		DefaultValue = FromParam->DefaultValue;
		return true;
	}
	return false;
}

void UMaterialExpressionDynamicParameter::Build(FMaterialEmitter& Em)
{
	FValueRef Result = Em.DynamicParameter(ParameterIndex, FVector4f(DefaultValue.R, DefaultValue.G, DefaultValue.B, DefaultValue.A));
	UE_MIR_CHECK(Em, Result);

	Em.Output(0, Em.Subscript(Result, 0));
	Em.Output(1, Em.Subscript(Result, 1));
	Em.Output(2, Em.Subscript(Result, 2));
	Em.Output(3, Em.Subscript(Result, 3));
	Em.Output(4, Em.Swizzle(Result, MIR::FSwizzleMask::XYZ()));		// RGB
	Em.Output(5, Result);											// RGBA
}

UMaterialExpressionCurveAtlasRowParameter::UMaterialExpressionCurveAtlasRowParameter(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
#if WITH_EDITORONLY_DATA
	bCollapsed = true;
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 1, 1, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 0, 1, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 0, 0, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 0, 0, 0, 1));
#endif // WITH_EDITORONLY_DATA

}

UObject* UMaterialExpressionCurveAtlasRowParameter::GetReferencedTexture() const
{
	return Atlas;
};

void UMaterialExpressionCurveAtlasRowParameter::GetTexturesForceMaterialRecompile(TArray<UTexture *> &Textures) const
{	
	if (Atlas)
	{
		Textures.AddUnique(Atlas);
	}
}

uint64 UMaterialExpressionCurveAtlasRowParameter::GetTexturesForceMaterialRecompileHash() const
{
	if (!Atlas || !Curve)
	{
		return 0;
	}

	FXxHash64Builder Builder;

	// The base material's baked ScalarParameter DefaultValue = Atlas->GetEditorCurveIndex(Curve).
	// We need to invalidate any time that resolved index could shift, which happens if
	// the CURRENT Curve's row in the atlas changes (curves added / removed / reordered or different Atlas texture).
	int32 CurveIndex = 0;
	if (!Atlas->GetEditorCurveIndex(Curve, CurveIndex))
	{
		return 0;
	}

	Builder.Update(&CurveIndex, sizeof(CurveIndex));
	return Builder.Finalize().Hash;
}

bool UMaterialExpressionCurveAtlasRowParameter::GetParameterValue(FMaterialParameterMetadata& OutMeta) const
{
	float Value = 0.0f;
	if (Atlas && Curve)
	{
		const int32 SlotIndex = Atlas->GetGradientCurves().Find(Curve);
		if (SlotIndex != INDEX_NONE)
		{
			Value = (float)SlotIndex;
		}
		OutMeta.bUsedAsAtlasPosition = true;
		OutMeta.ScalarCurve = Curve;
		OutMeta.ScalarAtlas = Atlas;
	}

	OutMeta.Value = Value;
	OutMeta.ExpressionGuid = ExpressionGUID;
	OutMeta.Group = Group;
	OutMeta.SortPriority = SortPriority;
	return true;
}

bool UMaterialExpressionCurveAtlasRowParameter::SetParameterValue(const FName& Name, const FMaterialParameterMetadata& Meta, EMaterialExpressionSetParameterValueFlags Flags)
{
	if (Name == ParameterName &&
		Meta.Value.Type == EMaterialParameterType::Scalar &&
		Meta.bUsedAsAtlasPosition)
	{
		const bool bHasCurveChanged = (Curve != Meta.ScalarCurve.Get());
		const bool bHasAtlasChanged = (Atlas != Meta.ScalarAtlas.Get());
		const bool bHasDefaultValueChanged = (DefaultValue != Meta.Value.AsScalar());
		if (bHasCurveChanged || bHasAtlasChanged || bHasDefaultValueChanged)
		{
			Curve = Meta.ScalarCurve.Get();
			Atlas = Meta.ScalarAtlas.Get();
			DefaultValue = Meta.Value.AsScalar();
			if (EnumHasAnyFlags(Flags, EMaterialExpressionSetParameterValueFlags::SendPostEditChangeProperty))
			{
				if (bHasCurveChanged)
				{
					UE::Materials::SendPostEditChangeProperty(this, GET_MEMBER_NAME_STRING_CHECKED(ThisClass, Curve));
				}
				if (bHasAtlasChanged)
				{
					UE::Materials::SendPostEditChangeProperty(this, GET_MEMBER_NAME_STRING_CHECKED(ThisClass, Atlas));
				}
				if (bHasDefaultValueChanged)
				{
					UE::Materials::SendPostEditChangeProperty(this, GET_MEMBER_NAME_STRING_CHECKED(ThisClass, DefaultValue));
				}
			}
		}

		if (EnumHasAnyFlags(Flags, EMaterialExpressionSetParameterValueFlags::AssignGroupAndSortPriority))
		{
			Group = Meta.Group;
			SortPriority = Meta.SortPriority;
		}
		return true;
	}
	return Super::SetParameterValue(Name, Meta, Flags);
}

bool UMaterialExpressionCurveAtlasRowParameter::CanEditChange(const FProperty* InProperty) const
{
	if (!Super::CanEditChange(InProperty))
	{
		return false;
	}

	if (InProperty && InProperty->GetFName() ==
		GET_MEMBER_NAME_CHECKED(UMaterialExpressionScalarParameter, DefaultValue))
	{
		// DefaultValue is always overridden
		return false;
	}

	return true;
}

void UMaterialExpressionCurveAtlasRowParameter::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	const FName PropertyName = PropertyChangedEvent.GetPropertyName();
	const bool bAtlasOrCurveChanged =
		(PropertyName == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, Atlas)) ||
		(PropertyName == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, Curve));

	if (bAtlasOrCurveChanged)
	{
		int32 SlotIndex = INDEX_NONE;
		if (Atlas && Curve)
		{
			SlotIndex = Atlas->GetGradientCurves().Find(Curve);
		}
		if (SlotIndex != INDEX_NONE)
		{
			DefaultValue = (float)SlotIndex;
		}
		else
		{
			DefaultValue = 0.0f;
		}
	}

	// Refresh DefaultValue node to reflect the value which will be used
	if (bAtlasOrCurveChanged)
	{
		UE::MaterialBuild::GetEngineHost().RefreshExpressionPropertyPin(*this, GET_MEMBER_NAME_CHECKED(UMaterialExpressionScalarParameter, DefaultValue));
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

void UMaterialExpressionCurveAtlasRowParameter::Build(FMaterialEmitter& Em)
{
	// Some error checking. Note that when bUseCustomPrimitiveData is true we don't rely on the Curve at all
	if (!Atlas && !Curve && !bUseCustomPrimitiveData)
	{
		UE_MIR_ERROR(Em, TEXT("The curve and atlas are not currently set."));
	}
	else if (!Atlas)
	{
		UE_MIR_ERROR(Em, TEXT("The atlas is not currently set."));
	}
	else if (!Curve && !bUseCustomPrimitiveData)
	{
		UE_MIR_ERROR(Em, TEXT("The curve is not currently set."));
	}

	// The row is a scalar parameter, which material function instances and layers can override.
	auto EmitRowParameter = [this, &Em](float Row)
	{
		FMaterialParameterMetadata Metadata;
		Metadata.Value = Row;
		return Em.Parameter(ParameterName, Metadata);
	};

	FValueRef Slot;
	int32 CurveIndex = 0;

	// Support for using the Custom Primitive Data to fetch an atlas index if that is chosen
	if (bUseCustomPrimitiveData)
	{
		Slot = Em.CustomPrimitiveDataFloat1(PrimitiveDataIndex, this);
	}
	else if (Curve && Atlas->GetEditorCurveIndex(Curve, CurveIndex))
	{
		// Retrieve the curve index directly from the atlas rather than relying on the scalar parameter defaults
		Slot = EmitRowParameter((float)CurveIndex);
	}
	else if (Em.IsCompatibilityMode())
	{
		// Compatibility: fall back to the serialized scalar default so content with a curve not in the atlas keeps compiling, matching the legacy translator.
		Slot = EmitRowParameter(DefaultValue);
	}
	else
	{
		// The curve is set but isn't part of the atlas, so there is no valid row to sample.
		Slot = Em.Error(TEXT("The curve is not contained within the atlas."));
	}

	const FValueRef Sample = Em.SampleCurveAtlas(Atlas, Slot, Em.InputDefaultFloat(&InputTime, 0.0f), MaterialTranslation::GetPrecisionFlags(Precision));

	Em.Output(0, Em.Swizzle(Sample, MIR::FSwizzleMask::XYZ()));
	Em.Output(1, Em.Subscript(Sample, 0));
	Em.Output(2, Em.Subscript(Sample, 1));
	Em.Output(3, Em.Subscript(Sample, 2));
	Em.Output(4, Em.Subscript(Sample, 3));
	Em.Output(5, Sample);
}

UMaterialExpressionColorRamp::UMaterialExpressionColorRamp(const FObjectInitializer& ObjectInitializer) 
	: Super(ObjectInitializer)
{
#if WITH_EDITOR
	ColorCurve = ObjectInitializer.CreateDefaultSubobject<UCurveLinearColor>(this, TEXT("ColorCurve"));

	// Initialize ColorCurve RGB value showing a white->black gradient. The material editor's "Reset to Default" uses the same preset.
	UE::ColorRampPresets::ApplyBuiltInPreset(UE::ColorRampPresets::Names::WhiteToBlack, ColorCurve->FloatCurves[0], ColorCurve->FloatCurves[1], ColorCurve->FloatCurves[2]);
#endif // WITH_EDITOR
}

void UMaterialExpressionColorRamp::Serialize(FArchive& Ar)
{
	TOptional<TGuardValue<TObjectPtr<UCurveLinearColor>>> ColorCurveGuard;
	if (Ar.IsSaving() && Ar.IsCooking())
	{
		ColorCurveGuard.Emplace(ColorCurve, nullptr);
	}

	Super::Serialize(Ar);
}

void UMaterialExpressionColorRamp::HandleCurvePropertyChanged(UCurveBase* Curve, EPropertyChangeType::Type ChangeType)
{
	if (Material)
	{
		UE::MaterialBuild::GetEngineHost().RefreshExpressionGraphNode(*this);
	}
}

void UMaterialExpressionColorRamp::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Color Ramp"));
}

void UMaterialExpressionColorRamp::Build(FMaterialEmitter& Em)
{	
	// Check that the ColorCurve is set
	if (!ColorCurve)
	{
		UE_MIR_ERROR(Em, TEXT("Missing ColorCurve"));
	}

	FValueRef InputValue = Em.CastToFloat(Em.InputDefaultFloat(&Input, ConstInput), 1);

	// If the input is constant, evaluate at compile time.
	if (const MIR::FConstant* Constant = MIR::As<MIR::FConstant>(InputValue))
	{
		FLinearColor ColorValue = ColorCurve->GetLinearColorValue(Constant->Float);
		Em.Output(0, Em.ConstantFloat4(ColorValue));
		return;
	}

	// Helper lambda to evaluate a curve
	auto EvaluateCurve = [&Em, InputValue](const FRichCurve& Curve) -> FValueRef
		{
			const int32 NumKeys = Curve.Keys.Num();

			switch (NumKeys)
			{
				case 0:
					return Em.ConstantFloat(0.0f);

				case 1:
					return Em.ConstantFloat(Curve.Keys[0].Value);

				case 2:
				{
					float StartTime = Curve.Keys[0].Time;
					float EndTime = Curve.Keys[1].Time;
					float StartValue = Curve.Keys[0].Value;
					float EndValue = Curve.Keys[1].Value;

					FValueRef TimeDelta = Em.ConstantFloat(EndTime - StartTime);
					FValueRef TimeDiff = Em.Subtract(InputValue, Em.ConstantFloat(StartTime));
					FValueRef Fraction = Em.Divide(TimeDiff, TimeDelta);

					return Em.Lerp(Em.ConstantFloat(StartValue), Em.ConstantFloat(EndValue), Fraction);
				}
			}

			FValueRef InValueVec = Em.Vector4(InputValue, InputValue, InputValue, InputValue);

			FValueRef Result = Em.ConstantFloat(Curve.Keys[0].Value);
			int32 i = 0;

			// Use vector operations for segments of 4
			for (; i < NumKeys - 4; i += 4)
			{
				FVector4f StartTimeVector(
					Curve.Keys[i].Time,
					Curve.Keys[i + 1].Time,
					Curve.Keys[i + 2].Time,
					Curve.Keys[i + 3].Time
				);
				FValueRef StartTimeVec = Em.ConstantFloat4(StartTimeVector);

				FVector4f EndTimeVector(
					Curve.Keys[i + 1].Time,
					Curve.Keys[i + 2].Time,
					Curve.Keys[i + 3].Time,
					Curve.Keys[i + 4].Time
				);
				FValueRef EndTimeVec = Em.ConstantFloat4(EndTimeVector);

				FVector4f StartValueVector(
					Curve.Keys[i].Value,
					Curve.Keys[i + 1].Value,
					Curve.Keys[i + 2].Value,
					Curve.Keys[i + 3].Value
				);
				FValueRef StartValueVec = Em.ConstantFloat4(StartValueVector);

				FVector4f EndValueVector(
					Curve.Keys[i + 1].Value,
					Curve.Keys[i + 2].Value,
					Curve.Keys[i + 3].Value,
					Curve.Keys[i + 4].Value
				);
				FValueRef EndValueVec = Em.ConstantFloat4(EndValueVector);

				FValueRef TimeDeltaVec = Em.Subtract(EndTimeVec, StartTimeVec);
				FValueRef ValueDeltaVec = Em.Subtract(EndValueVec, StartValueVec);

				FValueRef TimeDiffVec = Em.Subtract(InValueVec, StartTimeVec);
				FValueRef FractionVec = Em.Divide(TimeDiffVec, TimeDeltaVec);
				FValueRef SatFractionVec = Em.Saturate(FractionVec);
				FValueRef ContributionVec = Em.Multiply(ValueDeltaVec, SatFractionVec);

				FVector4f Ones(1.0f, 1.0f, 1.0f, 1.0f);
				FValueRef OnesVec = Em.ConstantFloat4(Ones);
				FValueRef ContributionSum = Em.Dot(ContributionVec, OnesVec);

				Result = Em.Add(Result, ContributionSum);
			}
			
			// Use scalar operations for the remaining keys
			for (; i < NumKeys - 1; i++)
			{
				float StartTime = Curve.Keys[i].Time;
				float EndTime = Curve.Keys[i + 1].Time;
				float StartValue = Curve.Keys[i].Value;
				float EndValue = Curve.Keys[i + 1].Value;

				FValueRef TimeDelta = Em.ConstantFloat(EndTime - StartTime);
				FValueRef ValueDelta = Em.ConstantFloat(EndValue - StartValue);
				FValueRef TimeDiff = Em.Subtract(InputValue, Em.ConstantFloat(StartTime));
				FValueRef Fraction = Em.Divide(TimeDiff, TimeDelta);
				FValueRef SatFraction = Em.Saturate(Fraction);
				FValueRef Contribution = Em.Multiply(ValueDelta, SatFraction);
				Result = Em.Add(Result, Contribution);
			}
			return Result;
		};

	FValueRef Red = EvaluateCurve(ColorCurve->FloatCurves[0]);
	FValueRef Green = EvaluateCurve(ColorCurve->FloatCurves[1]);
	FValueRef Blue = EvaluateCurve(ColorCurve->FloatCurves[2]);
	FValueRef Alpha = EvaluateCurve(ColorCurve->FloatCurves[3]);

	FValueRef FinalVector = Em.Vector4(Red, Green, Blue, Alpha);
	Em.Output(0, FinalVector);
}

// Visits the inputs reading from the outputs of Expression, with the object owning each input
static void ForEachInputConnectedTo(UMaterialExpression* Expression, TFunctionRef<void(UObject&, FExpressionInput&)> Visit)
{
	TConstArrayView<TObjectPtr<UMaterialExpression>> OwnerExpressions;
	if (Expression->Material)
	{
		OwnerExpressions = Expression->Material->GetPartial<FMaterialBuildData>().GetExpressions();
	}
	else if (Expression->Function)
	{
		OwnerExpressions = Expression->Function->GetExpressions();
	}

	for (UMaterialExpression* OwnerExpression : OwnerExpressions)
	{
		// Expressions whose class was removed can be null
		if (!OwnerExpression)
		{
			continue;
		}

		for (FExpressionInputIterator It{ OwnerExpression }; It; ++It)
		{
			if (It->Expression == Expression)
			{
				Visit(*OwnerExpression, *It.Input);
			}
		}
	}

	if (Expression->Material)
	{
		for (int32 PropertyIndex = 0; PropertyIndex < MP_MAX; ++PropertyIndex)
		{
			FExpressionInput* Input = Expression->Material->GetPartial<FMaterialBuildData>().GetExpressionInputForProperty(static_cast<EMaterialProperty>(PropertyIndex));
			if (Input && Input->Expression == Expression)
			{
				Visit(*Expression->Material, *Input);
			}
		}
	}
}

void UE::MaterialBuild::RemapInputsReadingOutputs(UMaterialExpression* Expression, const TArray<int32>& OldToNewPin)
{
	// Skip the scan over the whole material when every existing output kept its position, e.g. when attributes were only appended
	bool bAnyOutputMoved = false;
	for (int32 OldPinIndex = 0; OldPinIndex < OldToNewPin.Num(); ++OldPinIndex)
	{
		if (OldToNewPin[OldPinIndex] != OldPinIndex)
		{
			bAnyOutputMoved = true;
			break;
		}
	}

	if (!bAnyOutputMoved)
	{
		return;
	}

	ForEachInputConnectedTo(Expression, [&OldToNewPin](UObject& Owner, FExpressionInput& Input)
	{
		const int32 NewPinIndex = OldToNewPin.IsValidIndex(Input.OutputIndex) ? OldToNewPin[Input.OutputIndex] : INDEX_NONE;
		if (NewPinIndex == Input.OutputIndex)
		{
			return;
		}

		Owner.Modify();
		if (NewPinIndex == INDEX_NONE)
		{
			Input.Expression = nullptr;
		}
		else
		{
			Input.OutputIndex = NewPinIndex;
		}
	});
}

// The pin of Get/SetMaterialAttributes that carries all attributes. The pin of attribute i of the list is i + 1.
static constexpr int32 MaterialAttributesPinIndex = 0;

static void SetPinName(FExpressionInput& Pin, FName Name)
{
	Pin.InputName = Name;
}

static void SetPinName(FExpressionOutput& Pin, FName Name)
{
	Pin.OutputName = Name;
}

/**
 * Updates Pins after AttributeTypes was edited, so that it holds the material attributes pin followed by one pin per attribute type.
 * Pins follow their attribute type, so connections stay on the same attribute when scripts add, remove or reorder several types at once.
 */
template <typename ExpressionPinType>
static void SyncMaterialAttributePins(UMaterialExpression* Expression, TArray<FGuid>& AttributeTypes, const TArray<FGuid>& PreEditAttributeTypes, int32 EditedAttributeIndex, TArray<ExpressionPinType>& Pins, bool bOutputPins)
{
	// Entries added from the details panel are default initialized, so give them a default type. Keep types set by scripts.
	for (FGuid& AttributeID : AttributeTypes)
	{
		if (!AttributeID.IsValid())
		{
			AttributeID = FMaterialAttributeDefinitions::GetDefaultID();

			// Attempt to find a valid attribute that's not already listed
			for (const FGuid& VisibleAttributeID : FMaterialAttributeDefinitions::GetOrderedVisibleAttributeList())
			{
				if (!PreEditAttributeTypes.Contains(VisibleAttributeID) && !AttributeTypes.Contains(VisibleAttributeID))
				{
					AttributeID = VisibleAttributeID;
					break;
				}
			}
		}
	}

	UE::MaterialBuild::RemoveAddedRepeatedAttributes(Expression, AttributeTypes, PreEditAttributeTypes);

	// Nothing to update when the edit left the attribute list as it was
	if (AttributeTypes == PreEditAttributeTypes && Pins.Num() == AttributeTypes.Num() + 1)
	{
		return;
	}

	TArray<int32> NewToOldPin;
	TArray<int32> OldToNewPin;
	UE::MaterialBuild::MatchAttributePins(AttributeTypes, PreEditAttributeTypes, EditedAttributeIndex, NewToOldPin, OldToNewPin);

	UE::MaterialBuild::RemapPinItems(Pins, NewToOldPin, 0);
	for (int32 PinIndex = 1; PinIndex < Pins.Num(); ++PinIndex)
	{
		SetPinName(Pins[PinIndex], FName(*FMaterialAttributeDefinitions::GetDisplayNameForMaterial(AttributeTypes[PinIndex - 1], Expression->Material).ToString()));
	}

	if (bOutputPins)
	{
		UE::MaterialBuild::RemapInputsReadingOutputs(Expression, OldToNewPin);
	}

	UE::MaterialBuild::GetEngineHost().RemapExpressionGraphPins(*Expression, OldToNewPin, !bOutputPins, bOutputPins);
}

UMaterialExpressionGetMaterialAttributes::UMaterialExpressionGetMaterialAttributes(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
#if WITH_EDITORONLY_DATA
	bShowOutputNameOnPin = true;
#endif

#if WITH_EDITOR
	// Add default output pins
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("MaterialAttributes"), 0, 0, 0, 0, 0));

	CachedInputs.Empty();
	CachedInputs.Push(&MaterialAttributes);
#endif
}

int32 UMaterialExpressionGetMaterialAttributes::CreateOrGetOutputAttribute(EMaterialProperty Attribute)
{
	int32 OutputIndex = INDEX_NONE;
	if (Attribute == MP_MaterialAttributes)
	{
		OutputIndex = MaterialAttributesPinIndex;
	}
	else
	{
		FGuid AttributeId = FMaterialAttributeDefinitions::GetID(Attribute);
		if (AttributeGetTypes.Find(AttributeId, OutputIndex))
		{
			/**
			* Add one to compensate for the AttributeGetTypes list not containing MP_MaterialAttributes
			* It's none trivial to iterate the Outputs list for the matching attribute so this is a simpler solution.
			*/
			OutputIndex++;
		}
		else
		{
			int32 GetTypesIndex = AttributeGetTypes.Add(AttributeId);
			if(GetTypesIndex != INDEX_NONE)
			{
				PreEditChange(nullptr);
				FString AttributeName = FMaterialAttributeDefinitions::GetDisplayNameForMaterial(AttributeGetTypes[GetTypesIndex], Material).ToString();
				OutputIndex = Outputs.Add(FExpressionOutput(*AttributeName, 0, 0, 0, 0, 0));
			}
		}
	}
	return OutputIndex;
}

void UMaterialExpressionGetMaterialAttributes::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("GetMaterialAttributes"));
}

FName UMaterialExpressionGetMaterialAttributes::GetInputName(int32 InputIndex) const
{
	return NAME_None;
}

EMaterialValueType UMaterialExpressionGetMaterialAttributes::GetOutputValueType(int32 OutputIndex)
{
	// Call base class impl to get the type
	EMaterialValueType OutputType = Super::GetOutputValueType(OutputIndex);

	// Override the type if it's a ShadingModel type
	if (OutputIndex > MaterialAttributesPinIndex && ensure(OutputIndex < AttributeGetTypes.Num() + 1)) // "0th" place is the mandatory MaterialAttribute itself, skip it
	{
		EMaterialValueType PinType = FMaterialAttributeDefinitions::GetValueType(AttributeGetTypes[OutputIndex - 1]);
		if (PinType == MCT_ShadingModel)
		{
			OutputType = PinType;
		}
		else if (PinType == MCT_Substrate)
		{
			OutputType = PinType;
		}
	}

	return OutputType;
}

bool UMaterialExpressionGetMaterialAttributes::IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{	
	if (RecursionGuard.Contains(this))
	{
		return false;
	}
	RecursionGuard.Set(this);

	if (MaterialAttributes.Expression)
	{
		const bool bIsMaterialAttributes = IsResultMaterialAttributes(OutputIndex, RecursionGuard);
		if (!bIsMaterialAttributes && !AttributeGetTypes.IsValidIndex(OutputIndex - 1))
		{
			return false;
		}
		EMaterialValueType OutputType = bIsMaterialAttributes ? MCT_MaterialAttributes : FMaterialAttributeDefinitions::GetValueType(AttributeGetTypes[OutputIndex - 1]);
		switch (OutputType)
		{
			case MCT_Substrate: return true;
			case MCT_MaterialAttributes:
			{
				return MaterialAttributes.Expression->IsResultSubstrateMaterial(MaterialAttributes.OutputIndex, RecursionGuard);
			}
			default:break;
		}
	}
	return false;
}

void UMaterialExpressionGetMaterialAttributes::GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex)
{
	if (IsResultSubstrateMaterial(OutputIndex, {}))
	{
		MaterialAttributes.Expression->GatherSubstrateMaterialInfo(SubstrateMaterialInfo, MaterialAttributes.OutputIndex);
	}
}

FSubstrateOperator* UMaterialExpressionGetMaterialAttributes::SubstrateGenerateMaterialTopologyTree(struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, class UMaterialExpression* Parent, int32 OutputIndex)
{
	if (IsResultSubstrateMaterial(OutputIndex, {}))
	{
		return MaterialAttributes.Expression->SubstrateGenerateMaterialTopologyTree(SubstrateTranslatorData, Parent, MaterialAttributes.OutputIndex);
	}
	return nullptr;
}

void UMaterialExpressionGetMaterialAttributes::PreEditChange(FProperty* PropertyAboutToChange)
{
	// Backup attribute array so we can re-connect pins
	PreEditAttributeGetTypes = AttributeGetTypes;

	Super::PreEditChange(PropertyAboutToChange);
}

void UMaterialExpressionGetMaterialAttributes::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	if (PropertyChangedEvent.GetMemberPropertyName() == GET_MEMBER_NAME_CHECKED(UMaterialExpressionGetMaterialAttributes, AttributeGetTypes))
	{
		const int32 EditedAttributeIndex = PropertyChangedEvent.GetArrayIndex(PropertyChangedEvent.MemberProperty);
		SyncMaterialAttributePins(this, AttributeGetTypes, PreEditAttributeGetTypes, EditedAttributeIndex, Outputs, /*bOutputPins*/ true);
	}

	Super::PostEditChangeProperty( PropertyChangedEvent );
}

void UMaterialExpressionGetMaterialAttributes::PostLoad()
{
	Super::PostLoad();

	// Repair serialized attributes: assets can be saved with the output pins out of sync with the attribute list
	if (Outputs.Num() != AttributeGetTypes.Num() + 1)
	{
		UE_LOGF(LogMaterial, Warning, "%ls: output pins (%d) did not match the attribute list (%d) and were rebuilt; check connections to this node.", *GetPathName(), Outputs.Num(), AttributeGetTypes.Num());
		Outputs.SetNum(AttributeGetTypes.Num() + 1);
		if (Outputs[0].OutputName.IsNone())
		{
			Outputs[0] = FExpressionOutput(TEXT("MaterialAttributes"), 0, 0, 0, 0, 0);
		}
	}

	// Make sure all outputs have up to date display names
	for (int i = 1; i < Outputs.Num(); ++i)
	{
		const FString DisplayName = FMaterialAttributeDefinitions::GetDisplayNameForMaterial(AttributeGetTypes[i - 1], Material).ToString();
		Outputs[i].OutputName = *DisplayName;
	}
}

UMaterialExpressionSetMaterialAttributes::UMaterialExpressionSetMaterialAttributes(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	// Add default input pins
	Inputs.Reset();
	Inputs.Add(FMaterialAttributesInput());
}

uint64 UMaterialExpressionSetMaterialAttributes::GetConnectedInputs() const
{
	uint64 Out = 0ull;
	const int32 NumInputPins = AttributeSetTypes.Num();
	for (int32 PinIndex = 0; PinIndex < NumInputPins; ++PinIndex)
	{
		const uint64 Bitmask = FMaterialAttributeDefinitions::GetBitmask(AttributeSetTypes[PinIndex]);
		const EMaterialProperty Property = FMaterialAttributeDefinitions::GetProperty(AttributeSetTypes[PinIndex]);
		const FExpressionInput& AttributeInput = Inputs[PinIndex + 1];

		// If Anisotropy has been added to the SetMaterialAttributes list of attributes, but not connected, its input will be set to 0. 
		// This means that the material won't have any anisotropy effect. For this reason we by pass input marking.
		const bool bMarkInputAsConnected = Property != EMaterialProperty::MP_Anisotropy || (Property == EMaterialProperty::MP_Anisotropy && AttributeInput.GetTracedInput().Expression);
		if (bMarkInputAsConnected)
		{
			Out |= Bitmask;
		}
	}
	return Out;
}

void UMaterialExpressionSetMaterialAttributes::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("SetMaterialAttributes"));
}

void UMaterialExpressionSetMaterialAttributes::AnalyzeCachedData(IMaterialCachedExpressionAnalysis& Analysis)
{
	static const FGuid FirstPersonInterpolationAlphaGuid = FMaterialAttributeDefinitions::GetCustomAttributeID(TEXT("FirstPersonInterpolationAlpha"));
	static const FGuid TemporalResponsivenessGuid = FMaterialAttributeDefinitions::GetCustomAttributeID(TEXT("TemporalResponsiveness"));
	static const FGuid MotionVectorWorldOffsetGuid = FMaterialAttributeDefinitions::GetCustomAttributeID(TEXT("MotionVectorWorldOffset"));

	FMaterialCachedExpressionData& Data = Analysis.GetData();
	for (int32 PinIndex = 0; PinIndex < AttributeSetTypes.Num(); ++PinIndex)
	{
		// For this material attribute pin do we have something connected?
		const FGuid& Guid = AttributeSetTypes[PinIndex];
		const FExpressionInput& AttributeInput = Inputs[PinIndex + 1];
		const EMaterialProperty MaterialProperty = FMaterialAttributeDefinitions::GetProperty(Guid);
		if (AttributeInput.Expression)
		{
			Data.SetPropertyConnected(MaterialProperty);
			if (Guid == FirstPersonInterpolationAlphaGuid)
			{
				Data.bHasFirstPersonOutput = true;
			}
			else if (Guid == TemporalResponsivenessGuid)
			{
				Data.bUsesTemporalResponsiveness = true;
			}
			else if (Guid == MotionVectorWorldOffsetGuid)
			{
				Data.bUsesMotionVectorWorldOffset = true;
			}
		}
	}
}

TArrayView<FExpressionInput*> UMaterialExpressionSetMaterialAttributes::GetInputsView()
{
	CachedInputs.Empty();
	CachedInputs.Reserve(Inputs.Num());
	for (FExpressionInput& Input : Inputs)
	{
		CachedInputs.Push(&Input);
	}
	return CachedInputs;
}

FExpressionInput* UMaterialExpressionSetMaterialAttributes::GetInput(int32 InputIndex)
{
	return Inputs.IsValidIndex(InputIndex) ? &Inputs[InputIndex] : nullptr;
}

FName UMaterialExpressionSetMaterialAttributes::GetInputName(int32 InputIndex) const
{
	FName Name;

	if (InputIndex == MaterialAttributesPinIndex)
	{
		Name = *NSLOCTEXT("SetMaterialAttributes", "InputName", "MaterialAttributes").ToString();
	}
	else if (InputIndex > MaterialAttributesPinIndex)
	{
		Name = *FMaterialAttributeDefinitions::GetDisplayNameForMaterial(AttributeSetTypes[InputIndex-1], Material).ToString();
	}

	return Name;
}

EMaterialValueType UMaterialExpressionSetMaterialAttributes::GetInputValueType(int32 InputIndex)
{
	EMaterialValueType InputType = MCT_Unknown;

	if (InputIndex == MaterialAttributesPinIndex)
	{
		InputType = MCT_MaterialAttributes;
	}
	else if(InputIndex > MaterialAttributesPinIndex && InputIndex < AttributeSetTypes.Num() + 1)
	{
		InputType = FMaterialAttributeDefinitions::GetValueType(AttributeSetTypes[InputIndex - 1]);
		if (InputType == MCT_ShadingModel)
		{
			InputType = MCT_ShadingModel;
		}
		else if (InputType == MCT_Substrate)
		{
			InputType = MCT_Substrate;
		}
		else
		{
			InputType = MCT_Float3;
		}
	}

	return InputType;
}

int32 UMaterialExpressionSetMaterialAttributes::CreateOrGetInputAttribute(EMaterialProperty Attribute)
{
	int32 InputsIndex = INDEX_NONE;
	if (Attribute == MP_MaterialAttributes)
	{
		InputsIndex = MaterialAttributesPinIndex;
	}
	else
	{
		FGuid AttributeId = FMaterialAttributeDefinitions::GetID(Attribute);
		if (AttributeSetTypes.Find(AttributeId, InputsIndex))
		{
			/**
			* Add one to compensate for the AttributeGetTypes list not containing MP_MaterialAttributes
			* It's none trivial to iterate the Inputs list for the matching attribute so this is a simpler solution.
			*/
			InputsIndex++;
		}
		else
		{
			int32 SetTypesIndex = AttributeSetTypes.Add(AttributeId);
			if(SetTypesIndex != INDEX_NONE)
			{
				PreEditChange(nullptr);
				InputsIndex = Inputs.Add(FExpressionInput());
				if (Inputs.IsValidIndex(InputsIndex))
				{
					Inputs[InputsIndex].InputName = FName(*FMaterialAttributeDefinitions::GetDisplayNameForMaterial(AttributeSetTypes[SetTypesIndex], Material).ToString());
				}
			}
		}
	}
	return InputsIndex;
}

bool UMaterialExpressionSetMaterialAttributes::ConnectInputAttribute(EMaterialProperty Attribute, UMaterialExpression* Expression, int32 OutputIndex)
{
	int32 Index = CreateOrGetInputAttribute(Attribute);
	if(Expression && OutputIndex != INDEX_NONE && Inputs.IsValidIndex(Index))
	{
		Inputs[Index].Connect(OutputIndex, Expression);
		return Inputs[Index].IsConnected();
	}
	return false;
}

bool UMaterialExpressionSetMaterialAttributes::GetSubstrateMaterialInputIndex(int32 OutputIndex, int32& InputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	for (InputIndex = Inputs.Num() - 1; InputIndex > MaterialAttributesPinIndex; InputIndex--)
	{
		if (GetInputValueType(InputIndex) == MCT_Substrate && Inputs[InputIndex].IsConnected())
		{
			return true;
		}
	}

	//MA input is always in position 0
	InputIndex = MaterialAttributesPinIndex;
	if(GetInputValueType(InputIndex) == MCT_MaterialAttributes && Inputs[InputIndex].IsConnected())
	{
		return Inputs[InputIndex].Expression->IsResultSubstrateMaterial(Inputs[InputIndex].OutputIndex, RecursionGuard);
	}	

	return false;
}

bool UMaterialExpressionSetMaterialAttributes::IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	if (RecursionGuard.Contains(this))
	{
		return false;
	}
	RecursionGuard.Set(this);

	int32 InputIndex = INDEX_NONE;
	return GetSubstrateMaterialInputIndex(OutputIndex, InputIndex, RecursionGuard);
}

void UMaterialExpressionSetMaterialAttributes::GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex)
{
	int32 InputIndex = INDEX_NONE;
	if(GetSubstrateMaterialInputIndex(OutputIndex, InputIndex))
	{
		Inputs[InputIndex].Expression->GatherSubstrateMaterialInfo(SubstrateMaterialInfo, Inputs[InputIndex].OutputIndex);
	}
}

FSubstrateOperator* UMaterialExpressionSetMaterialAttributes::SubstrateGenerateMaterialTopologyTree(struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, UMaterialExpression* Parent, int32 OutputIndex)
{
	int32 InputIndex = INDEX_NONE;
	if (GetSubstrateMaterialInputIndex(OutputIndex, InputIndex))
	{
		return Inputs[InputIndex].Expression->SubstrateGenerateMaterialTopologyTree(SubstrateTranslatorData, Parent, Inputs[InputIndex].OutputIndex);
	}
	return nullptr;
}

void UMaterialExpressionSetMaterialAttributes::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(TEXT("Allows assigning values to specific inputs on a material attributes pin. Any unconnected inputs will be unchanged."), 40, OutToolTip);
}

void UMaterialExpressionSetMaterialAttributes::PreEditChange(FProperty* PropertyAboutToChange)
{
	// Backup attribute array so we can re-connect pins
	PreEditAttributeSetTypes = AttributeSetTypes;

	Super::PreEditChange(PropertyAboutToChange);
}

void UMaterialExpressionSetMaterialAttributes::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	if (PropertyChangedEvent.GetMemberPropertyName() == GET_MEMBER_NAME_CHECKED(UMaterialExpressionSetMaterialAttributes, AttributeSetTypes))
	{
		const int32 EditedAttributeIndex = PropertyChangedEvent.GetArrayIndex(PropertyChangedEvent.MemberProperty);
		SyncMaterialAttributePins(this, AttributeSetTypes, PreEditAttributeSetTypes, EditedAttributeIndex, Inputs, /*bOutputPins*/ false);
	}

	Super::PostEditChangeProperty( PropertyChangedEvent );
}

void UMaterialExpressionSetMaterialAttributes::PostLoad()
{
	Super::PostLoad();

	// Repair serialized attributes: assets can be saved with the input pins out of sync with the attribute list, and consumers index Inputs[PinIndex + 1]
	if (Inputs.Num() != AttributeSetTypes.Num() + 1)
	{
		UE_LOGF(LogMaterial, Warning, "%ls: input pins (%d) did not match the attribute list (%d) and were rebuilt; check connections to this node.", *GetPathName(), Inputs.Num(), AttributeSetTypes.Num());
		Inputs.SetNum(AttributeSetTypes.Num() + 1);
	}

	// Make sure all inputs have up to date display names
	for (int32 i = 1; i < Inputs.Num(); ++i)
	{
		Inputs[i].InputName = FName(*FMaterialAttributeDefinitions::GetDisplayNameForMaterial(AttributeSetTypes[i - 1], Material).ToString());
	}
}

// Returns the MaterialAttributes aggregate attribute index of the given attribute, INDEX_NONE for attributes without one (deprecated).
static int32 GetMaterialAttributeIndex(const FGuid& AttributeID)
{
	return UE::MaterialAggregate::FindAttributeIndexByName(*MaterialAttributesAggregate::Get(), *FMaterialAttributeDefinitions::GetAttributeName(AttributeID));
}

// Verifies that the attribute ids in the MaterialAttributes expression are valid (e.g. no duplicates, proper mapping).
// Returns null on success, otherwise the error value for the caller to flow (see UE_MIR_CHECK).
static FValueRef CheckMaterialAttributesExpression(FMaterialEmitter& Em, TConstArrayView<FGuid> AttributeIds)
{
	const UMaterialAggregate* Aggregate = MaterialAttributesAggregate::Get();

	for (int32 i = 0; i < AttributeIds.Num(); ++i)
	{
		for (int j = i + 1; j < AttributeIds.Num(); ++j)
		{
			if (AttributeIds[i] == AttributeIds[j])
			{
				return Em.Error(TEXT("Duplicate attribute types."));
			}
		}

		const FString& AttributeName = FMaterialAttributeDefinitions::GetAttributeName(AttributeIds[i]);
		if (UE::MaterialAggregate::FindAttributeIndexByName(*Aggregate, *AttributeName) == INDEX_NONE)
		{
			// Deprecated attributes (e.g. WorldDisplacement, TessellationMultiplier) are still registered in FMaterialAttributeDefinitions but were dropped from MaterialAttributesAggregate.
			// The legacy translator silently no-ops them so mirror that in Compatibility mode. Strict mode still errors so authors fix stale slots.
			// MIREmitter::Aggregate drops unknown-name assignments at lowering, so a continue here is enough.
			if (Em.IsCompatibilityMode())
			{
				continue;
			}
			return Em.Errorf(TEXT("Unknown material attribute '%s' on Get/SetMaterialAttributes pin %d."), *AttributeName, i);
		}
	}
	return {};
}

// Emits the registered default value of an attribute that no longer has a slot in MaterialAttributesAggregate.
// Deprecated attributes still live in FMaterialAttributeDefinitions.
static FValueRef ConstantDeprecatedAttributeDefault(FMaterialEmitter& Em, FGuid const& AttributeID)
{
	const MIR::FType Type = Em.TypeFromMaterialValue(FMaterialAttributeDefinitions::GetValueType(AttributeID));
	TOptional<MIR::FPrimitive> const Primitive = Type.AsPrimitive();
	if (!Primitive || Primitive->IsMatrix())
	{
		return Em.Errorf(TEXT("Removed material attribute '%s' has type '%s'. Expected a scalar or vector."),
			*FMaterialAttributeDefinitions::GetAttributeName(AttributeID), *Type.GetSpelling());
	}

	return Em.ConstantPrimitive(Type, FMaterialAttributeDefinitions::GetDefaultValue(AttributeID));
}

// Compatibility mode: whether a SetMaterialAttributes attribute pin connected to an expression with no value gives the
// attribute default instead of the base's attribute, like legacy compiling the pin to INDEX_NONE for that attribute.
// Custom output attributes are left to the base, there is no default to assign them.
static bool IsConnectedPinWithoutValueDefaulted(FMaterialEmitter& Em, const FExpressionInput& Pin, const FGuid& AttributeID)
{
	return Em.IsCompatibilityMode()
		&& Em.IsInputConnected(&Pin)
		&& !FMaterialAttributeDefinitions::GetCustomAttribute(AttributeID)
		&& GetMaterialAttributeIndex(AttributeID) != INDEX_NONE;
}

void UMaterialExpressionGetMaterialAttributes::Build(FMaterialEmitter& Em)
{
	UE_MIR_CHECK(Em, CheckMaterialAttributesExpression(Em, AttributeGetTypes));

	// Built for a single output, the pass-through output 0 reads the input in the requested variant and any other output
	// reads only its attribute.
	const int32 RequestedOutput = Em.GetRequestedOutput();
	FMaterialAttributesSlice InputSlice = RequestedOutput == 0 ? FMaterialAttributesSlice::FromVariant(Em.GetVariant()) : FMaterialAttributesSlice::Whole();
	if (RequestedOutput > 0 && AttributeGetTypes.IsValidIndex(RequestedOutput - 1))
	{
		const int32 AttributeIndex = GetMaterialAttributeIndex(AttributeGetTypes[RequestedOutput - 1]);
		if (AttributeIndex == INDEX_NONE)
		{
			// A deprecated attribute's default doesn't depend on the input, see below.
			Em.Output(RequestedOutput, ConstantDeprecatedAttributeDefault(Em, AttributeGetTypes[RequestedOutput - 1]));
			return;
		}
		InputSlice = FMaterialAttributesSlice::Single(AttributeIndex);
	}

	FValueRef Input = Em.TryInput(&MaterialAttributes, InputSlice.ToVariant());
	UE_MIR_CHECK(Em, Input);

	// Legacy translator can silently pass a non MaterialAttributes value through a FunctionInput and it broadcasts to all properties.
	// Allow on compatibility mode, though this is likely never an intentional setup. Error on strict mode.
	const MIR::FAggregate* MIRMaterialAttributes = Em.GetMaterialAttributesAggregate();

	MaterialTranslation::ApplyStaticSwitchPrimitive(Em, Input);

	const bool bBroadcastNonAggregate = Em.IsCompatibilityMode() && Input.IsValid() && !Em.IsMaterialAttributes(Input->Type);

	FValueRef Prototype;
	if (!bBroadcastNonAggregate)
	{
		Prototype = Em.CheckIsAggregate(Input, MIRMaterialAttributes);
		UE_MIR_CHECK(Em, Prototype);

		// When the MaterialAttributes input is disconnected, fall back to a default aggregate.
		if (!Prototype)
		{
			Prototype = Em.DefaultMaterialAttributes();
		}
	}

	if (RequestedOutput == INDEX_NONE || RequestedOutput == 0)
	{
		Em.Output(0, bBroadcastNonAggregate ? Input : Prototype);
	}

	// Lookup by AttributeID-derived name covers both standard and custom-output slots uniformly.
	for (int32 i = 0; i < AttributeGetTypes.Num(); ++i)
	{
		if (RequestedOutput != INDEX_NONE && i + 1 != RequestedOutput)
		{
			continue;
		}

		FString const& AttributeName = FMaterialAttributeDefinitions::GetAttributeName(AttributeGetTypes[i]);
		int32 const AttributeIndex = MIRMaterialAttributes->FindAttributeIndex(*AttributeName);
		if (AttributeIndex == INDEX_NONE)
		{
			// Deprecated attributes (e.g. WorldDisplacement, TessellationMultiplier) are still registered in FMaterialAttributeDefinitions.
			// CheckMaterialAttributesExpression lets them through on the Compatibility mode only and errors out on the strict mode before reaching here.
			Em.Output(i + 1, ConstantDeprecatedAttributeDefault(Em, AttributeGetTypes[i]));
			continue;
		}

		FValueRef SlotValue;
		if (bBroadcastNonAggregate)
		{
			SlotValue = Input;
		}
		else
		{
			SlotValue = MaterialTranslation::ReadMaterialAttributePin(Em, Prototype, AttributeIndex);

			// Custom output slots are Optional attributes, intentionally left null unless assigned so the builder
			// knows which slots were explicitly assigned. That null leaks through Subscript here as an invalid
			// FValueRef, which would cause Em.Output to skip binding, and any downstream reader to error.
			// Mirror the legacy behavior and fall back to the attribute default.
			if (!SlotValue.IsValid() && Prototype.IsValid())
			{
				SlotValue = MaterialTranslation::EmitMaterialAttributeTypeDefault(Em, AttributeIndex);
			}
		}

		Em.Output(i + 1, SlotValue);
	}
}

void UMaterialExpressionSetMaterialAttributes::Build(FMaterialEmitter& Em)
{
	UE_MIR_CHECK(Em, CheckMaterialAttributesExpression(Em, AttributeSetTypes));

	// The translator emits custom outputs by their expression class. If the module of the class isn't loaded, the output would be
	// missing from the shader, so report it.
	for (int32 i = 0; i < AttributeSetTypes.Num(); ++i)
	{
		const FMaterialCustomOutputAttributeDefinition* Custom = FMaterialAttributeDefinitions::GetCustomAttribute(AttributeSetTypes[i]);
		if (Custom && !Custom->GetExpressionClass() && Inputs[i + 1].IsConnected())
		{
			UE_MIR_ERROR(Em, TEXT("The custom output attribute %s is unavailable without Engine."), *Custom->AttributeName);
		}
	}

	// Built for a single attribute, only the attribute's own pin is read, and the base only if that pin yields no value.
	const FMaterialAttributesSlice Slice = FMaterialAttributesSlice::FromVariant(Em.GetVariant());
	int32 SlicePinIndex = INDEX_NONE;
	bool bSlicePinHasValue = false;
	if (!Slice.IsWhole())
	{
		SlicePinIndex = AttributeSetTypes.IndexOfByPredicate([&Slice](const FGuid& AttributeID) { return GetMaterialAttributeIndex(AttributeID) == Slice.GetAttributeIndex(); });
		if (SlicePinIndex != INDEX_NONE)
		{
			// Read like in the pin loop below.
			FValueRef SlicePinValue = Em.TryAttributePinInput(&Inputs[SlicePinIndex + 1], GetMaterialAttributeIndex(AttributeSetTypes[SlicePinIndex]));
			UE_MIR_CHECK(Em);
			bSlicePinHasValue = static_cast<bool>(SlicePinValue) || IsConnectedPinWithoutValueDefaulted(Em, Inputs[SlicePinIndex + 1], AttributeSetTypes[SlicePinIndex]);
		}
	}

	FValueRef Prototype = bSlicePinHasValue ? FValueRef{} : Em.TryInput(&Inputs[0]);
	UE_MIR_CHECK(Em, Prototype);

	const MIR::FAggregate* MIRMaterialAttributes = Em.GetMaterialAttributesAggregate();

	// Compatibility mode: a non-MaterialAttributes value on the MA base pin is routed to BaseColor only (the rest default), matching legacy CompileStaticSwitchBranch. Strict mode errors via CheckIsAggregate.
	if (Em.IsCompatibilityMode())
	{
		if (Prototype.IsValid() && !Em.IsMaterialAttributes(Prototype->Type))
		{
			// Seed a prototype carrying only BaseColor; the attribute pins below layer over it, so an explicit BaseColor pin takes precedence.
			const MIR::FAttributeAssignment BaseColorAssignment = { *FMaterialAttributeDefinitions::GetAttributeName(MP_BaseColor), Prototype };
			Prototype = Em.Aggregate(MIRMaterialAttributes, {}, MakeArrayView(&BaseColorAssignment, 1));
		}
	}
	else
	{
		Prototype = Em.CheckIsAggregate(Prototype, MIRMaterialAttributes);
	}

	// Som custom output attributes are grouped as siblings under the same custom output expression class.
	// For example TransmittanceColor and ThinTranslucentSurfaceCoverage are both managed by UMaterialExpressionThinTranslucentMaterialOutput.
	// If we only partially set the group attributes, then we want to at default all the unset siblings here.
	TArray<FMaterialCustomOutputAttributeDefinition> AllCustomAttribs;
	FMaterialAttributeDefinitions::GetCustomAttributeList(AllCustomAttribs);

	MIR::TTemporaryArray<MIR::FAttributeAssignment> Assignments{ AttributeSetTypes.Num() + AllCustomAttribs.Num() };
	int32 NumAssignments = 0;

	TSet<UClass*> TouchedClasses;
	TSet<FGuid> UserSetGuids;

	for (int32 i = 0; i < AttributeSetTypes.Num(); ++i)
	{
		if (!Slice.IsWhole() && i != SlicePinIndex)
		{
			continue;
		}

		// Attribute pins hold whole values, whatever attribute this expression is built for.
		FValueRef Value = Em.TryAttributePinInput(&Inputs[i + 1], GetMaterialAttributeIndex(AttributeSetTypes[i]));
		if (!Value && IsConnectedPinWithoutValueDefaulted(Em, Inputs[i + 1], AttributeSetTypes[i]))
		{
			const int32 SlotIndex = GetMaterialAttributeIndex(AttributeSetTypes[i]);
			Assignments[NumAssignments++] = { *FMaterialAttributeDefinitions::GetAttributeName(AttributeSetTypes[i]), MaterialTranslation::EmitMaterialAttributeTypeDefault(Em, SlotIndex) };
		}
		else if (Value)
		{
			FGuid const& AttributeID = AttributeSetTypes[i];
			FString const& AttributeName = FMaterialAttributeDefinitions::GetAttributeName(AttributeID);
			Assignments[NumAssignments++] = { *AttributeName, Value };
			UserSetGuids.Add(AttributeID);

			if (FMaterialCustomOutputAttributeDefinition const* Custom = FMaterialAttributeDefinitions::GetCustomAttribute(AttributeID))
			{
				if (UClass* ExpressionClass = Custom->GetExpressionClass())
				{
					TouchedClasses.Add(ExpressionClass);
				}
			}
		}
	}
	UE_MIR_CHECK(Em);

	if (!TouchedClasses.IsEmpty())
	{
		const int32 FirstCustomSlot = MIRMaterialAttributes->Attributes.Num() - AllCustomAttribs.Num();

		for (int32 i = 0; i < AllCustomAttribs.Num(); ++i)
		{
			FMaterialCustomOutputAttributeDefinition const& Sibling = AllCustomAttribs[i];
			if (!TouchedClasses.Contains(Sibling.GetExpressionClass()))
			{
				continue;
			}
			if (UserSetGuids.Contains(Sibling.AttributeID))
			{
				continue;
			}
			// If the prototype already carries this sibling, let it pass through unchanged.
			const int32 SiblingSlotIndex = FirstCustomSlot + i;
			if (Prototype && Em.Subscript(Prototype, SiblingSlotIndex))
			{
				continue;
			}
			Assignments[NumAssignments++] = { *Sibling.AttributeName, MaterialTranslation::EmitMaterialAttributeTypeDefault(Em, SiblingSlotIndex) };
		}
	}

	Prototype = Em.Aggregate(MIRMaterialAttributes, Prototype, Assignments.Left(NumAssignments));

	Em.Output(0, Prototype);
}

#endif // WITH_EDITOR
