// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/MaterialExpressionUMSL.h"

#include "Curves/CurveLinearColor.h"
#include "Curves/CurveLinearColorAtlas.h"
#include "Engine/Font.h"
#include "Engine/Texture.h"
#include "Engine/Texture2D.h"
#include "Engine/Texture2DArray.h"
#include "Engine/TextureCollection.h"
#include "Engine/TextureCube.h"
#include "Engine/TextureCubeArray.h"
#include "Engine/ToonProfile.h"
#include "Engine/UserDefinedEnum.h"
#include "Engine/VolumeTexture.h"
#include "MaterialCache/MaterialCacheAttribute.h"
#include "MaterialCache/MaterialCacheField.h"
#include "MaterialCache/MaterialCacheVirtualTextureTag.h"
#include "Materials/MaterialExpressionGraphData.h"
#include "Materials/MaterialParameterCollection.h"
#include "Materials/MaterialParameters.h"
#include "SparseVolumeTexture/SparseVolumeTexture.h"
#include "Textures/TextureSamplerType.h"
#include "VT/RuntimeVirtualTexture.h"

#if WITH_EDITOR
#include "EdGraph/EdGraphNode.h"
#include "EdGraph/EdGraphPin.h"
#include "Hash/xxhash.h"
#include "Materials/Material.h"
#include "Materials/MaterialAggregate.h"
#include "Materials/MaterialAttributeDefinitionMap.h"
#include "Materials/MaterialAttributesAggregate.h"
#include "Materials/UMSLCodeUsage.h"
#include "Materials/MaterialEnumeration.h"
#include "Materials/MaterialExpressionMaterialCache.h"
#include "Materials/MaterialExpressionPerInstanceCustomData.h"
#include "Materials/MaterialExpressionPerInstanceRandom.h"
#include "Materials/MaterialExpressionSceneColor.h"
#include "Materials/MaterialExpressionSetMaterialAttributes.h"
#include "Materials/MaterialExpressionVertexInterpolator.h"
#include "Materials/MaterialExpressionWorldPosition.h"
#include "Materials/MaterialExpressionUtils.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/VirtualTextureTranslation.h"
#include "Materials/UMSLCompiler.h"
#include "Materials/UMSLCompilerPrivate.h"
#include "RenderUtils.h"
#include "RHIShaderPlatform.h"
#include "RHIStrings.h"
#include "SceneTypes.h"
#include "StaticParameterSet.h"

int32 FMaterialExpressionUMSLParameter::GetNumFloatComponents() const
{
	switch (Type)
	{
		case EMaterialExpressionUMSLParameterType::Float:  return 1;
		case EMaterialExpressionUMSLParameterType::Float2: return 2;
		case EMaterialExpressionUMSLParameterType::Float3: return 3;
		case EMaterialExpressionUMSLParameterType::Float4: return 4;
		default:                                               return 0;
	}
}

int32 FMaterialExpressionUMSLParameter::GetNumDoubleComponents() const
{
	switch (Type)
	{
		case EMaterialExpressionUMSLParameterType::Double:  return 1;
		case EMaterialExpressionUMSLParameterType::Double2: return 2;
		case EMaterialExpressionUMSLParameterType::Double3: return 3;
		case EMaterialExpressionUMSLParameterType::Double4: return 4;
		default:                                                return 0;
	}
}

bool FMaterialExpressionUMSLParameter::IsTexture() const
{
	return Type >= EMaterialExpressionUMSLParameterType::Texture2D && Type <= EMaterialExpressionUMSLParameterType::TextureExternal;
}

UClass* FMaterialExpressionUMSLParameter::GetObjectValueClass() const
{
	switch (Type)
	{
		case EMaterialExpressionUMSLParameterType::Texture2D:             return UTexture::StaticClass();
		case EMaterialExpressionUMSLParameterType::TextureCube:           return UTextureCube::StaticClass();
		case EMaterialExpressionUMSLParameterType::Texture2DArray:        return UTexture2DArray::StaticClass();
		case EMaterialExpressionUMSLParameterType::TextureCubeArray:      return UTextureCubeArray::StaticClass();
		case EMaterialExpressionUMSLParameterType::Texture3D:             return UVolumeTexture::StaticClass();
		case EMaterialExpressionUMSLParameterType::VirtualTexture:        return UTexture2D::StaticClass();
		case EMaterialExpressionUMSLParameterType::TextureExternal:       return UTexture::StaticClass();
		case EMaterialExpressionUMSLParameterType::Font:                  return UFont::StaticClass();
		case EMaterialExpressionUMSLParameterType::RuntimeVirtualTexture: return URuntimeVirtualTexture::StaticClass();
		case EMaterialExpressionUMSLParameterType::SparseVolumeTexture:   return USparseVolumeTexture::StaticClass();
		case EMaterialExpressionUMSLParameterType::TextureCollection:     return UTextureCollection::StaticClass();
		case EMaterialExpressionUMSLParameterType::ParameterCollection:   return UMaterialParameterCollection::StaticClass();
		case EMaterialExpressionUMSLParameterType::ToonProfile:           return UToonProfile::StaticClass();
		case EMaterialExpressionUMSLParameterType::MaterialCacheField:    return UMaterialCacheField::StaticClass();
		default:                                                              return nullptr;
	}
}

bool FMaterialExpressionUMSLParameter::SupportsCustomPrimitiveData() const
{
	return GetNumFloatComponents() > 0 || Type == EMaterialExpressionUMSLParameterType::ChannelMask;
}

bool FMaterialExpressionUMSLParameter::SupportsChannelNames() const
{
	return GetNumFloatComponents() > 1 || IsTexture();
}

bool FMaterialExpressionUMSLParameter::SupportsPrecision() const
{
	using EType = EMaterialExpressionUMSLParameterType;
	return GetNumFloatComponents() > 0 || GetNumDoubleComponents() > 0 || IsTexture()
		|| Type == EType::ChannelMask || Type == EType::Font || Type == EType::CurveAtlasRow;
}

// The type of the pin of an input declared Type. Bool vectors have no material value type: their pin takes any value,
// which the code reads as the declared type (see GetInputType).
static EMaterialValueType MaterialExpressionUMSLTypeToValueType(EMaterialExpressionUMSLType Type)
{
	switch (Type)
	{
		case EMaterialExpressionUMSLType::Bool1:   return MCT_Bool;
		case EMaterialExpressionUMSLType::Bool2:   return MCT_Unknown;
		case EMaterialExpressionUMSLType::Bool3:   return MCT_Unknown;
		case EMaterialExpressionUMSLType::Bool4:   return MCT_Unknown;
		case EMaterialExpressionUMSLType::UInt1:   return MCT_UInt1;
		case EMaterialExpressionUMSLType::UInt2:   return MCT_UInt2;
		case EMaterialExpressionUMSLType::UInt3:   return MCT_UInt3;
		case EMaterialExpressionUMSLType::UInt4:   return MCT_UInt4;
		case EMaterialExpressionUMSLType::Float1:  return MCT_Float1;
		case EMaterialExpressionUMSLType::Float2:  return MCT_Float2;
		case EMaterialExpressionUMSLType::Float3:  return MCT_Float3;
		case EMaterialExpressionUMSLType::Float4:  return MCT_Float4;
		case EMaterialExpressionUMSLType::Double1: return MCT_LWCScalar;
		case EMaterialExpressionUMSLType::Double2: return MCT_LWCVector2;
		case EMaterialExpressionUMSLType::Double3: return MCT_LWCVector3;
		case EMaterialExpressionUMSLType::Double4: return MCT_LWCVector4;
		case EMaterialExpressionUMSLType::MaterialAttributes: return MCT_MaterialAttributes;
		case EMaterialExpressionUMSLType::Texture:         return MCT_Texture;
		case EMaterialExpressionUMSLType::Texture2D:        return MCT_Texture2D;
		case EMaterialExpressionUMSLType::TextureCube:      return MCT_TextureCube;
		case EMaterialExpressionUMSLType::Texture2DArray:   return MCT_Texture2DArray;
		case EMaterialExpressionUMSLType::TextureCubeArray: return MCT_TextureCubeArray;
		case EMaterialExpressionUMSLType::Texture3D:        return MCT_VolumeTexture;
		case EMaterialExpressionUMSLType::TextureExternal: return MCT_TextureExternal;
		case EMaterialExpressionUMSLType::VirtualTexture:  return MCT_TextureVirtual;
		case EMaterialExpressionUMSLType::MeshPaintVirtualTexture: return MCT_TextureMeshPaint;
		case EMaterialExpressionUMSLType::Unknown:
		default: return MCT_Unknown;
	}
}

namespace UE::MaterialExpressionUMSL::Private
{

using FParameter = FMaterialExpressionUMSLParameter;
using EParameterType = EMaterialExpressionUMSLParameterType;

// Whether a texture of the given material value type can be bound to a parameter of the given type.
static bool IsTextureCompatible(EParameterType Type, EMaterialValueType TextureType)
{
	switch (Type)
	{
		case EParameterType::Texture2D:        return TextureType == MCT_Texture2D || TextureType == MCT_TextureVirtual;
		case EParameterType::TextureCube:      return TextureType == MCT_TextureCube;
		case EParameterType::Texture2DArray:   return TextureType == MCT_Texture2DArray;
		case EParameterType::TextureCubeArray: return TextureType == MCT_TextureCubeArray;
		case EParameterType::Texture3D:        return TextureType == MCT_VolumeTexture;
		case EParameterType::VirtualTexture:   return TextureType == MCT_TextureVirtual;
		case EParameterType::TextureExternal:  return TextureType == MCT_TextureExternal;
		default:                               return false;
	}
}

// The identifier closest to Name: its letters, digits and underscores, the words the other characters separate joined
// with their first letter in upper case, e.g. WetSand for "Wet sand"; prefixed by an underscore if it starts with a digit.
static FString MakeIdentifier(FStringView Name)
{
	FString Identifier;
	bool bWordStart = false;
	for (const TCHAR Char : Name)
	{
		const bool bIsIdentifierChar = Char == '_' || (Char < 128 && FChar::IsAlnum(Char));
		if (!bIsIdentifierChar)
		{
			bWordStart = true;
			continue;
		}
		Identifier += bWordStart ? FChar::ToUpper(Char) : Char;
		bWordStart = false;
	}
	if (!Identifier.IsEmpty() && FChar::IsDigit(Identifier[0]))
	{
		Identifier.InsertAt(0, TEXT('_'));
	}
	return Identifier;
}

// The entries of Enumeration, a UEnum or a material enumeration provider, those material instances choose from, named
// by what they show, e.g. WetSand for "Wet Sand", with their values. Named by the source text, as the code must read the
// same names in every culture.
static TArray<TPair<FString, double>> GetEnumerationEntries(const UObject* Enumeration)
{
	TArray<TPair<FString, double>> Entries;
	if (const UEnum* Enum = Cast<UEnum>(Enumeration))
	{
		// Like the widget of material instances: without the _MAX of user defined enums, nor the hidden entries.
		const int32 NumEntries = Enum->IsA<UUserDefinedEnum>() ? Enum->NumEnums() - 1 : Enum->NumEnums();
		for (int32 Index = 0; Index < NumEntries; ++Index)
		{
			if (!Enum->HasMetaData(TEXT("Hidden"), Index))
			{
				Entries.Emplace(MakeIdentifier(Enum->GetDisplayNameTextByIndex(Index).BuildSourceString()), static_cast<double>(Enum->GetValueByIndex(Index)));
			}
		}
	}
	else if (const IMaterialEnumerationProvider* Provider = Cast<IMaterialEnumerationProvider>(Enumeration))
	{
		Provider->ForEachEntry([&Entries](FName Name, int32 Value) { Entries.Emplace(MakeIdentifier(Name.ToString()), static_cast<double>(Value)); });
	}
	return Entries;
}

// The enumeration the code reads the value of Parameter as an enum of (see GetEnumerationName): the one of a float with
// the Enumeration control, which material instances edit; null if none.
static const UObject* GetCodeEnumeration(const FParameter& Parameter)
{
	const bool bHasEnumeration = Parameter.Type == EParameterType::Float && !Parameter.bUseCustomPrimitiveData && Parameter.ControlType == EMaterialScalarParameterControlType::Enumeration;
	return bHasEnumeration ? Parameter.Enumeration.Get() : nullptr;
}

// The name of the enum the code reads the value of Parameter as: its EnumerationName, or the one made from its
// enumeration if empty.
static FString GetEnumerationName(const FParameter& Parameter)
{
	return Parameter.EnumerationName.IsEmpty() ? FParameter::MakeEnumerationName(GetCodeEnumeration(Parameter)) : Parameter.EnumerationName;
}

// The name of the channel of given index, R to A, the code reads the channel by: the source text, as the code must read
// the same names in every culture.
static FString GetChannelName(const FParameterChannelNames& ChannelNames, int32 Index)
{
	const FText* const Names[] = { &ChannelNames.R, &ChannelNames.G, &ChannelNames.B, &ChannelNames.A };
	return Names[Index]->BuildSourceString();
}

// The value of a ChannelMask: 1 in its channel, 0 in the others.
static FLinearColor GetChannelMaskValue(const FParameter& Parameter)
{
	FLinearColor Value(0.0f, 0.0f, 0.0f, 0.0f);
	Value.Component(FMath::Clamp<int32>(Parameter.MaskChannel, 0, 3)) = 1.0f;
	return Value;
}

// What identifies Parameter in its expression: its id, or one made from its name if it has none, e.g. a parameter saved
// before parameters had ids. Names differing by case are the same name.
static FGuid GetParameterId(const FParameter& Parameter)
{
	return Parameter.Id.IsValid() ? Parameter.Id : FGuid::NewDeterministicGuid(Parameter.Name.ToString().ToLower());
}

// Row of the curve in the atlas of a CurveAtlasRow parameter, 0 when it isn't in it.
static int32 GetCurveAtlasRow(const FParameter& Parameter)
{
	int32 Row = 0;
	if (Parameter.Atlas && Parameter.Curve && !Parameter.Atlas->GetEditorCurveIndex(Parameter.Curve, Row))
	{
		Row = 0;
	}
	return Row;
}

// The page texture of a Font parameter of the given value, null if it has none.
static UTexture* GetFontTexture(const UFont* Font, int32 Page)
{
	return Font && Font->Textures.IsValidIndex(Page) ? Font->Textures[Page].Get() : nullptr;
}

// Whether Value is the asset of a parameter of Type, an asset type other than textures and fonts, then OutObject is it.
static bool TryGetObjectOfValue(EParameterType Type, const FMaterialParameterValue& Value, UObject*& OutObject)
{
	switch (Value.Type)
	{
		case EMaterialParameterType::RuntimeVirtualTexture: OutObject = Value.RuntimeVirtualTexture; return Type == EParameterType::RuntimeVirtualTexture;
		case EMaterialParameterType::SparseVolumeTexture:   OutObject = Value.SparseVolumeTexture;   return Type == EParameterType::SparseVolumeTexture;
		case EMaterialParameterType::TextureCollection:     OutObject = Value.TextureCollection;     return Type == EParameterType::TextureCollection;
		case EMaterialParameterType::ParameterCollection:   OutObject = Value.ParameterCollection;   return Type == EParameterType::ParameterCollection;
		case EMaterialParameterType::ToonProfile:           OutObject = Value.ToonProfile;           return Type == EParameterType::ToonProfile;
		case EMaterialParameterType::MaterialCacheField:    OutObject = Value.MaterialCacheField;    return Type == EParameterType::MaterialCacheField;
		default:                                            return false;
	}
}

// Returns the metadata material instances read the parameter with, the value being the default one. SortPriority and
// ExpressionGuid are set by the expression, which knows the parameter's position and its own identity.
static FMaterialParameterMetadata MakeParameterMetadata(const FParameter& Parameter)
{
	FMaterialParameterMetadata Meta;
	if (Parameter.GetNumFloatComponents() == 1)
	{
		Meta.Value = Parameter.ScalarValue;
	}
	else if (Parameter.GetNumFloatComponents() > 1)
	{
		Meta.Value = Parameter.VectorValue;
	}
	else if (Parameter.GetNumDoubleComponents() > 0)
	{
		Meta.Value = FVector4d(Parameter.DoubleVectorValue);
	}
	else if (Parameter.IsTexture())
	{
		Meta.Value = Cast<UTexture>(Parameter.ObjectValue.Get());
		Meta.SamplerType = Parameter.SamplerType.GetValue();
	}
	else
	{
		switch (Parameter.Type)
		{
			case EParameterType::Bool:
				Meta.Value = Parameter.bBoolValue;
				Meta.bDynamicSwitchParameter = !Parameter.bStatic;
				break;

			case EParameterType::ChannelMask:
				Meta.Value = GetChannelMaskValue(Parameter);
				break;

			case EParameterType::ComponentMask:
				Meta.Value = FMaterialParameterValue(Parameter.bComponentMaskR, Parameter.bComponentMaskG, Parameter.bComponentMaskB, Parameter.bComponentMaskA);
				break;

			case EParameterType::Font:
				Meta.Value = FMaterialParameterValue(Cast<UFont>(Parameter.ObjectValue.Get()), Parameter.FontPage);
				break;

			case EParameterType::CurveAtlasRow:
				Meta.Value = (float)GetCurveAtlasRow(Parameter);
				break;

			case EParameterType::RuntimeVirtualTexture:
				Meta.Value = FMaterialParameterValue(Cast<URuntimeVirtualTexture>(Parameter.ObjectValue.Get()));
				break;

			case EParameterType::SparseVolumeTexture:
				Meta.Value = FMaterialParameterValue(Cast<USparseVolumeTexture>(Parameter.ObjectValue.Get()));
				break;

			case EParameterType::TextureCollection:
				Meta.Value = FMaterialParameterValue(static_cast<const UTextureCollection*>(Cast<UTextureCollection>(Parameter.ObjectValue.Get())));
				break;

			case EParameterType::ParameterCollection:
				Meta.Value = FMaterialParameterValue(static_cast<const UMaterialParameterCollection*>(Cast<UMaterialParameterCollection>(Parameter.ObjectValue.Get())));
				break;

			case EParameterType::ToonProfile:
				Meta.Value = FMaterialParameterValue(Cast<UToonProfile>(Parameter.ObjectValue.Get()));
				break;

			case EParameterType::MaterialCacheField:
				Meta.Value = FMaterialParameterValue(Cast<UMaterialCacheField>(Parameter.ObjectValue.Get()));
				break;

			default:
				checkNoEntry();
				break;
		}
	}

	const bool bUseCustomPrimitiveData = Parameter.SupportsCustomPrimitiveData() && Parameter.bUseCustomPrimitiveData;
	if (bUseCustomPrimitiveData)
	{
		Meta.PrimitiveDataIndex = Parameter.PrimitiveDataIndex;
	}

	Meta.Description = Parameter.Description;
	Meta.Group = Parameter.Group;
	Meta.TrueLabel = Parameter.TrueLabel;
	Meta.FalseLabel = Parameter.FalseLabel;
	if (Parameter.SupportsChannelNames())
	{
		Meta.ChannelNames = Parameter.ChannelNames;
	}
	Meta.bUsedAsChannelMask = Parameter.Type == EParameterType::ChannelMask;

	// The custom primitive data, not material instances, sets the value of a scalar read from it.
	if (Parameter.Type == EParameterType::Float && !bUseCustomPrimitiveData)
	{
		switch (Parameter.ControlType)
		{
			case EMaterialScalarParameterControlType::Numeric:
				if (Parameter.SliderMax > Parameter.SliderMin)
				{
					Meta.ScalarMin = Parameter.SliderMin;
					Meta.ScalarMax = Parameter.SliderMax;
				}
				break;

			case EMaterialScalarParameterControlType::Enumeration:
				Meta.ScalarEnumeration = Parameter.Enumeration;
				break;

			case EMaterialScalarParameterControlType::EnumerationIndex:
				Meta.ScalarEnumerationIndex = Parameter.EnumerationIndex;
				break;
		}
	}

	if (Parameter.Type == EParameterType::CurveAtlasRow && Parameter.Atlas && Parameter.Curve)
	{
		Meta.bUsedAsAtlasPosition = true;
		Meta.ScalarCurve = Parameter.Curve.Get();
		Meta.ScalarAtlas = Parameter.Atlas.Get();
	}

	return Meta;
}

// Sets the default value of the parameter to the value of the metadata, if it is of the type of the parameter.
static bool SetParameterValueFromMetadata(FParameter& Parameter, const FMaterialParameterMetadata& Meta)
{
	const FMaterialParameterValue& Value = Meta.Value;
	switch (Value.Type)
	{
		case EMaterialParameterType::Scalar:
			if (Parameter.Type == EParameterType::Float)
			{
				Parameter.ScalarValue = Value.AsScalar();
				return true;
			}
			if (Parameter.Type == EParameterType::CurveAtlasRow)
			{
				// The row is the one of the curve in the atlas, which the metadata of a row has.
				if (Meta.bUsedAsAtlasPosition)
				{
					Parameter.Atlas = Meta.ScalarAtlas.LoadSynchronous();
					Parameter.Curve = Meta.ScalarCurve.LoadSynchronous();
				}
				return true;
			}
			return false;

		case EMaterialParameterType::Vector:
			if (Parameter.GetNumFloatComponents() > 1)
			{
				Parameter.VectorValue = Value.AsLinearColor();
				return true;
			}
			if (Parameter.Type == EParameterType::ChannelMask)
			{
				// The first channel set, like a Channel Mask Parameter expression.
				const FLinearColor Color = Value.AsLinearColor();
				Parameter.MaskChannel = Color.R > 0.0f ? EChannelMaskParameterColor::Red : Color.G > 0.0f ? EChannelMaskParameterColor::Green : Color.B > 0.0f ? EChannelMaskParameterColor::Blue : EChannelMaskParameterColor::Alpha;
				return true;
			}
			return false;

		case EMaterialParameterType::DoubleVector:
			if (Parameter.GetNumDoubleComponents() > 0)
			{
				Parameter.DoubleVectorValue = Value.AsVector4d();
				return true;
			}
			return false;

		case EMaterialParameterType::StaticSwitch:
			if (Parameter.Type == EParameterType::Bool)
			{
				Parameter.bBoolValue = Value.AsStaticSwitch();
				return true;
			}
			return false;

		case EMaterialParameterType::StaticComponentMask:
			if (Parameter.Type == EParameterType::ComponentMask)
			{
				Parameter.bComponentMaskR = Value.Bool[0];
				Parameter.bComponentMaskG = Value.Bool[1];
				Parameter.bComponentMaskB = Value.Bool[2];
				Parameter.bComponentMaskA = Value.Bool[3];
				return true;
			}
			return false;

		case EMaterialParameterType::Font:
			if (Parameter.Type == EParameterType::Font)
			{
				Parameter.ObjectValue = Value.Font.Value;
				Parameter.FontPage = Value.Font.Page;
				return true;
			}
			return false;

		case EMaterialParameterType::Texture:
			if (!Parameter.IsTexture() || (Value.Texture && !IsTextureCompatible(Parameter.Type, Value.Texture->GetMaterialType())))
			{
				return false;
			}

			// A new texture sets the sampler type, like it does on a texture parameter expression.
			if (Value.Texture && Parameter.ObjectValue != Value.Texture)
			{
				Parameter.SamplerType = UE::Textures::GetSamplerTypeForTexture(Value.Texture);
			}
			Parameter.ObjectValue = Value.Texture;
			return true;

		case EMaterialParameterType::RuntimeVirtualTexture:
		case EMaterialParameterType::SparseVolumeTexture:
		case EMaterialParameterType::TextureCollection:
		case EMaterialParameterType::ParameterCollection:
		case EMaterialParameterType::ToonProfile:
		case EMaterialParameterType::MaterialCacheField:
		{
			UObject* Object = nullptr;
			if (TryGetObjectOfValue(Parameter.Type, Value, Object))
			{
				Parameter.ObjectValue = Object;
				return true;
			}
			return false;
		}

		default:
			return false;
	}
}

static MIR::EPrecisionFlags GetPrecisionFlags(EMaterialExpressionPrecision Precision)
{
	switch (Precision)
	{
		case EMaterialExpressionPrecision::Full: return MIR::EPrecisionFlags::FullRequested;
		case EMaterialExpressionPrecision::Half: return MIR::EPrecisionFlags::HalfRequested;
		default:                                 return MIR::EPrecisionFlags::None;
	}
}

// Emits the value of a parameter the code reads, like a parameter expression of its type, marked up with its precision
// like the output of one. Vector and double vector parameters are float4s and double4s: the code reads as many
// components as the type has.
static MIR::FValueRef EmitParameter(FMaterialEmitter& Em, const FParameter& Parameter)
{
	MIR::FValueRef Value = Em.Parameter(Parameter.Name, MakeParameterMetadata(Parameter), { .SamplerType = Parameter.SamplerType });
	const int32 NumFloatComponents = Parameter.GetNumFloatComponents();
	const int32 NumDoubleComponents = Parameter.GetNumDoubleComponents();
	if (NumFloatComponents > 1 && NumFloatComponents < 4)
	{
		Value = Em.Cast(Value, MIR::FType::MakeFloatVector(NumFloatComponents));
	}
	else if (NumDoubleComponents > 0 && NumDoubleComponents < 4)
	{
		Value = Em.Cast(Value, NumDoubleComponents == 1 ? MIR::FType::MakeDoubleScalar() : MIR::FType::MakeDoubleVector(NumDoubleComponents));
	}
	return Parameter.SupportsPrecision() ? Em.ApplyPrecisionMarkup(Value, GetPrecisionFlags(Parameter.Precision)) : Value;
}

// Emits the CurveAtlasRow parameter Parameter, an object whose curve the code samples, e.g. Gradient.Sample(Time). Its row
// is a scalar parameter material instances override, like the one of a Curve Atlas Row Parameter expression.
static MIR::FValueRef EmitCurveAtlasRow(FMaterialEmitter& Em, const FParameter& Parameter)
{
	if (!Parameter.Atlas || !Parameter.Curve)
	{
		return Em.Errorf(TEXT("Parameter '%s' has no atlas or no curve."), *Parameter.Name.ToString());
	}
	const MIR::FValueRef Row = Em.Parameter(Parameter.Name, MakeParameterMetadata(Parameter));
	if (Row.IsPoison())
	{
		return Row;
	}
	return Em.Object({ .Kind = EMaterialObject::CurveAtlasRow, .Asset = Parameter.Atlas.Get(), .ParameterName = Parameter.Name, .Value = Row,
		.Precision = GetPrecisionFlags(Parameter.Precision) });
}

// The type of the values of an input declared DeclaredType, void for an input of unknown type and for material
// attributes, which the emitter declares (see GetInputType).
static MIR::FType GetValueType(EMaterialExpressionUMSLType DeclaredType)
{
	using EType = EMaterialExpressionUMSLType;
	switch (DeclaredType)
	{
		case EType::Bool1:                   return MIR::FType::MakeBoolScalar();
		case EType::Bool2:                   return MIR::FType::MakeBoolVector(2);
		case EType::Bool3:                   return MIR::FType::MakeBoolVector(3);
		case EType::Bool4:                   return MIR::FType::MakeBoolVector(4);
		case EType::UInt1:                   return MIR::FType::MakeIntScalar();
		case EType::UInt2:                   return MIR::FType::MakeIntVector(2);
		case EType::UInt3:                   return MIR::FType::MakeIntVector(3);
		case EType::UInt4:                   return MIR::FType::MakeIntVector(4);
		case EType::Float1:                  return MIR::FType::MakeFloatScalar();
		case EType::Float2:                  return MIR::FType::MakeFloatVector(2);
		case EType::Float3:                  return MIR::FType::MakeFloatVector(3);
		case EType::Float4:                  return MIR::FType::MakeFloatVector(4);
		case EType::Double1:                 return MIR::FType::MakeDoubleScalar();
		case EType::Double2:                 return MIR::FType::MakeDoubleVector(2);
		case EType::Double3:                 return MIR::FType::MakeDoubleVector(3);
		case EType::Double4:                 return MIR::FType::MakeDoubleVector(4);
		case EType::Texture2D:               return MIR::FType::MakeTexture2D();
		case EType::TextureCube:             return MIR::FType::MakeTextureCube();
		case EType::Texture2DArray:          return MIR::FType::MakeTexture2DArray();
		case EType::TextureCubeArray:        return MIR::FType::MakeTextureCubeArray();
		case EType::Texture3D:               return MIR::FType::MakeTexture3D();
		case EType::TextureExternal:         return MIR::FType::MakeTextureExternal();
		case EType::VirtualTexture:          return MaterialTranslation::GetVirtualTextureType();
		case EType::MeshPaintVirtualTexture: return MaterialTranslation::GetMeshPaintVirtualTextureType();
		default:                             return MIR::FType::MakeVoid();
	}
}

// The type the code reads an input declared DeclaredType as. Void for the type of its value: an input of unknown type,
// or a texture, an object that doesn't convert.
static MIR::FType GetInputType(FMaterialEmitter& Em, EMaterialExpressionUMSLType DeclaredType)
{
	if (DeclaredType == EMaterialExpressionUMSLType::MaterialAttributes)
	{
		return Em.GetMaterialAttributesType();
	}
	const MIR::FType Type = GetValueType(DeclaredType);
	return Type.IsPrimitive() ? Type : MIR::FType::MakeVoid();
}

// Reads the input of Expression at Index, as its declared type (see GetInputType).
static MIR::FValueRef ReadInput(FMaterialEmitter& Em, const UMaterialExpressionUMSL& Expression, int32 Index)
{
	const MIR::FValueRef Value = Em.Input(&Expression.Inputs[Index].Input);
	if (!Value || Em.IsInvalid())
	{
		return Value;
	}
	const MIR::FType Type = GetInputType(Em, Expression.Inputs[Index].Type);
	return Type.IsVoid() ? Value : Em.Cast(Value, Type);
}

// Declares what Expression provides its code with on Compiler: its inputs, by name and as in[i], its parameters, its
// material cache tags, and its output pins, out[i]. The parameters with an enumeration are read as its enum, declared once
// for the parameters sharing it (see ValidateEnumeration). Called once Expression is validated (see Build).
static void DeclareHost(FUMSLCompiler& Compiler, const UMaterialExpressionUMSL& Expression)
{
	const UMaterialExpressionUMSL* const ExpressionPtr = &Expression;
	Compiler.DeclareInputs(Expression.Inputs.Num(), [ExpressionPtr](FMaterialEmitter& Em, int32 Index) { return ReadInput(Em, *ExpressionPtr, Index); });
	Compiler.DeclareOutputs(FMath::Max(Expression.NumOutputs, 1));
	for (int32 Index = 0; Index < Expression.Inputs.Num(); ++Index)
	{
		if (!Expression.Inputs[Index].Name.IsNone())
		{
			Compiler.DeclareValue({ .Name = Expression.Inputs[Index].Name.ToString(), .KindNoun = TEXT("an input"),
				.Read = [ExpressionPtr, Index](FMaterialEmitter& Em) { return ReadInput(Em, *ExpressionPtr, Index); } });
		}
	}

	// By name: validated, the names of two enums differ by more than case.
	TMap<FString, FUMSLType> Enums;
	for (const FParameter& Parameter : Expression.Parameters)
	{
		FUMSLHostValue Value{ .Name = Parameter.Name.ToString(), .KindNoun = TEXT("a parameter") };
		if (const UObject* Enumeration = GetCodeEnumeration(Parameter))
		{
			const FString EnumName = GetEnumerationName(Parameter);
			const FUMSLType* Enum = Enums.Find(EnumName);
			Value.Type = Enum ? *Enum : Enums.Add(EnumName, Compiler.DeclareEnum(EnumName, GetEnumerationEntries(Enumeration)));
		}
		if (Parameter.SupportsChannelNames())
		{
			const int32 NumChannels = Parameter.IsTexture() ? 4 : Parameter.GetNumFloatComponents();
			for (int32 Channel = 0; Channel < NumChannels; ++Channel)
			{
				Value.Channels.Add(GetChannelName(Parameter.ChannelNames, Channel));
			}
		}
		const FParameter* const ParameterPtr = &Parameter;
		if (Parameter.Type == EParameterType::CurveAtlasRow)
		{
			Value.Read = [ParameterPtr](FMaterialEmitter& Em) { return EmitCurveAtlasRow(Em, *ParameterPtr); };
		}
		else
		{
			Value.Read = [ParameterPtr](FMaterialEmitter& Em) { return EmitParameter(Em, *ParameterPtr); };
		}
		Compiler.DeclareValue(MoveTemp(Value));
	}

	for (const FMaterialExpressionUMSLMaterialCacheTag& Tag : Expression.MaterialCacheTags)
	{
		const FMaterialExpressionUMSLMaterialCacheTag* const TagPtr = &Tag;
		Compiler.DeclareValue({ .Name = Tag.Name.ToString(), .KindNoun = TEXT("a material cache tag"), .Read = [TagPtr](FMaterialEmitter& Em)
		{
			return Em.Object({ .Kind = EMaterialObject::MaterialCacheTag, .Asset = TagPtr->Tag.Get(), .ParameterName = TagPtr->Name });
		} });
	}
}

// The kinds of names a UMSL expression declares for its code. They share one namespace.
enum class EHostNameKind : uint8
{
	Input,
	Parameter,

	// The name of the enum the code reads a parameter with an enumeration as.
	Enumeration,
	MaterialCacheTag,
};

// Why Name, which Subject describes, e.g. "Input name 'Foo'", can't be a name of kind Kind Expression declares for its
// code, empty if it can: it is an identifier, reserved by neither the language nor a type the expression declares, and
// names nothing else the expression declares. Index is the index of the input, parameter or tag the name replaces the
// name of, of the parameter of an enumeration, or INDEX_NONE. Names differing only by case are the same name, like
// material parameter names, although the code reads them case sensitively. Parameters may share the name of an enum
// (see ValidateEnumeration).
static FString ValidateHostName(const UMaterialExpressionUMSL& Expression, EHostNameKind Kind, const FString& Subject, const FString& Name, int32 Index)
{
	if (!FUMSLCompiler::IsIdentifier(Name))
	{
		return FString::Printf(TEXT("%s is not an identifier the code can read: use letters, digits and underscores, not starting with a digit."), *Subject);
	}
	if (FUMSLCompiler::IsReservedName(Name))
	{
		return FString::Printf(TEXT("%s is reserved by the language."), *Subject);
	}
	for (const UMaterialAggregate* Aggregate : UMaterialExpressionUMSL::GetCodeAggregates())
	{
		if (FUMSLCompiler::GetAggregateTypeName(Aggregate->GetFName()).Equals(Name, ESearchCase::IgnoreCase))
		{
			return FString::Printf(TEXT("%s is the name of a type of the code."), *Subject);
		}
	}

	const TCHAR* const AlreadyUsed = TEXT("already used (names aren't case sensitive)");
	const FName HostName(*Name);
	for (int32 Other = 0; Other < Expression.Inputs.Num(); ++Other)
	{
		if (Expression.Inputs[Other].Name == HostName && !(Kind == EHostNameKind::Input && Other == Index))
		{
			return FString::Printf(TEXT("%s is %s."), *Subject, Kind == EHostNameKind::Input ? AlreadyUsed : TEXT("the name of an input"));
		}
	}

	// The parameter a parameter replaces, or whose enumeration is named, is checked by its new self.
	const bool bIsOfParameter = Kind == EHostNameKind::Parameter || Kind == EHostNameKind::Enumeration;
	for (int32 Other = 0; Other < Expression.Parameters.Num(); ++Other)
	{
		const FParameter& Parameter = Expression.Parameters[Other];
		if (bIsOfParameter && Other == Index)
		{
			continue;
		}
		if (Parameter.Name == HostName)
		{
			return FString::Printf(TEXT("%s is %s."), *Subject, Kind == EHostNameKind::Parameter ? AlreadyUsed : TEXT("the name of a parameter"));
		}
		if (Kind != EHostNameKind::Enumeration && GetCodeEnumeration(Parameter) && GetEnumerationName(Parameter).Equals(Name, ESearchCase::IgnoreCase))
		{
			return FString::Printf(TEXT("%s is the UMSL name of the enumeration of parameter '%s'."), *Subject, *Parameter.Name.ToString());
		}
	}

	for (int32 Other = 0; Other < Expression.MaterialCacheTags.Num(); ++Other)
	{
		if (Expression.MaterialCacheTags[Other].Name == HostName && !(Kind == EHostNameKind::MaterialCacheTag && Other == Index))
		{
			return FString::Printf(TEXT("%s is %s."), *Subject, Kind == EHostNameKind::MaterialCacheTag ? AlreadyUsed : TEXT("the name of a material cache tag"));
		}
	}
	return FString();
}

// The error of the enum the code reads Parameter of Expression as, of the entries of Enumeration, empty if none: its
// name is a name of the expression (see ValidateHostName), which parameters of the same enumeration share, and its
// values are named apart. ReplacedIndex is the index of the parameter Parameter replaces, if any.
static FString ValidateEnumeration(const UMaterialExpressionUMSL& Expression, const FParameter& Parameter, const UObject* Enumeration, int32 ReplacedIndex)
{
	const FString Name = Parameter.Name.ToString();
	const FString EnumName = GetEnumerationName(Parameter);
	const FString Subject = FString::Printf(TEXT("UMSL name '%s' of the enumeration of parameter '%s'"), *EnumName, *Name);
	if (FString Error = ValidateHostName(Expression, EHostNameKind::Enumeration, Subject, EnumName, ReplacedIndex); !Error.IsEmpty())
	{
		return Error;
	}
	if (Parameter.Name == FName(*EnumName))
	{
		return FString::Printf(TEXT("%s is the name of the parameter."), *Subject);
	}
	for (int32 Index = 0; Index < Expression.Parameters.Num(); ++Index)
	{
		const FParameter& Other = Expression.Parameters[Index];
		const UObject* OtherEnumeration = Index != ReplacedIndex ? GetCodeEnumeration(Other) : nullptr;
		const FString OtherEnumName = OtherEnumeration ? GetEnumerationName(Other) : FString();
		if (!OtherEnumeration || !OtherEnumName.Equals(EnumName, ESearchCase::IgnoreCase))
		{
			continue;
		}
		if (!OtherEnumName.Equals(EnumName, ESearchCase::CaseSensitive))
		{
			return FString::Printf(TEXT("%s differs only by case from '%s', the one of parameter '%s'."), *Subject, *OtherEnumName, *Other.Name.ToString());
		}
		if (OtherEnumeration != Enumeration)
		{
			return FString::Printf(TEXT("UMSL name '%s' names the enumerations of parameters '%s' and '%s', which differ."), *EnumName, *Other.Name.ToString(), *Name);
		}
	}

	const TArray<TPair<FString, double>> Entries = GetEnumerationEntries(Enumeration);
	if (Entries.IsEmpty())
	{
		return FString::Printf(TEXT("Enumeration '%s' of parameter '%s' has no entries."), *Enumeration->GetName(), *Name);
	}
	for (int32 Index = 0; Index < Entries.Num(); ++Index)
	{
		if (Entries[Index].Key.IsEmpty())
		{
			return FString::Printf(TEXT("An entry of enumeration '%s' of parameter '%s' has no letter or digit the code can name it by."), *Enumeration->GetName(), *Name);
		}

		// The lexer reads a keyword as one after the '::' too, e.g. EWeather::if.
		int32 Arity = 0;
		if (UE::UMSL::Private::ClassifyKeyword(Entries[Index].Key, Arity) != UE::UMSL::Private::TK_Identifier)
		{
			return FString::Printf(TEXT("An entry of enumeration '%s' of parameter '%s' is named '%s' in the code, which is a keyword."), *Enumeration->GetName(), *Name, *Entries[Index].Key);
		}
		for (int32 Other = 0; Other < Index; ++Other)
		{
			if (Entries[Other].Key.Equals(Entries[Index].Key, ESearchCase::CaseSensitive))
			{
				return FString::Printf(TEXT("Two entries of enumeration '%s' of parameter '%s' are named '%s' in the code."), *Enumeration->GetName(), *Name, *Entries[Index].Key);
			}
		}
	}
	return FString();
}

// The error of Parameter of Expression, empty if none, the textures validated for Platform (see
// UMaterialExpressionUMSL::ValidateParameter).
static FString ValidateParameter(const UMaterialExpressionUMSL& Expression, const FParameter& Parameter, int32 ReplacedIndex, EShaderPlatform Platform)
{
	if (Parameter.Name.IsNone())
	{
		return TEXT("Parameters must have a name.");
	}
	const FString Name = Parameter.Name.ToString();
	if (FString Error = ValidateHostName(Expression, EHostNameKind::Parameter, FString::Printf(TEXT("Parameter name '%s'"), *Name), Name, ReplacedIndex); !Error.IsEmpty())
	{
		return Error;
	}
	const FString TypeName = UEnum::GetDisplayValueAsText(Parameter.Type).ToString();
	if (UObject* Object = Parameter.GetObjectValueClass() ? Parameter.ObjectValue.Get() : nullptr)
	{
		if (!Object->IsA(Parameter.GetObjectValueClass()))
		{
			return FString::Printf(TEXT("'%s', the default value of parameter '%s', is not a %s."), *Object->GetName(), *Name, *Parameter.GetObjectValueClass()->GetName());
		}
		const UTexture* Texture = Parameter.IsTexture() ? Cast<UTexture>(Object) : nullptr;
		if (Texture && !IsTextureCompatible(Parameter.Type, Texture->GetMaterialType()))
		{
			return FString::Printf(TEXT("Texture '%s' of parameter '%s' is not a %s."), *Texture->GetName(), *Name, *TypeName);
		}
		FString SamplerError;
		if (Texture && !MaterialExpressionUtils::VerifySamplerType(Platform, nullptr, Texture, Parameter.SamplerType, SamplerError))
		{
			return FString::Printf(TEXT("Parameter '%s': %s"), *Name, *SamplerError);
		}
		if (Parameter.Type == EParameterType::Font && !GetFontTexture(Cast<UFont>(Object), Parameter.FontPage))
		{
			return FString::Printf(TEXT("Font '%s' of parameter '%s' has no page %d."), *Object->GetName(), *Name, Parameter.FontPage);
		}
	}

	// The code reads a channel by its name like a swizzle, e.g. Color.Hue as Color.r. Only the channels of the type count.
	if (Parameter.SupportsChannelNames())
	{
		const int32 NumChannels = Parameter.IsTexture() ? 4 : Parameter.GetNumFloatComponents();
		for (int32 Index = 0; Index < NumChannels; ++Index)
		{
			const FString ChannelName = GetChannelName(Parameter.ChannelNames, Index);
			if (ChannelName.IsEmpty())
			{
				continue;
			}
			if (!FUMSLCompiler::IsIdentifier(ChannelName))
			{
				return FString::Printf(TEXT("Channel name '%s' of parameter '%s' is not an identifier the code can read: use letters, digits and underscores, not starting with a digit."), *ChannelName, *Name);
			}
			if (FUMSLCompiler::IsSwizzle(ChannelName))
			{
				return FString::Printf(TEXT("Channel name '%s' of parameter '%s' reads as a swizzle: the code reads channels by name or as x, y, z and w (or r, g, b and a)."), *ChannelName, *Name);
			}
			for (int32 Other = 0; Other < Index; ++Other)
			{
				if (ChannelName.Equals(GetChannelName(Parameter.ChannelNames, Other), ESearchCase::CaseSensitive))
				{
					return FString::Printf(TEXT("Channel name '%s' of parameter '%s' names two channels."), *ChannelName, *Name);
				}
			}
		}
	}
	if (Parameter.Type == EParameterType::CurveAtlasRow && Parameter.Atlas && Parameter.Curve && !Parameter.Atlas->GetGradientCurves().Contains(Parameter.Curve))
	{
		return FString::Printf(TEXT("Curve '%s' of parameter '%s' is not in atlas '%s'."), *Parameter.Curve->GetName(), *Name, *Parameter.Atlas->GetName());
	}
	if (Parameter.SupportsCustomPrimitiveData() && Parameter.bUseCustomPrimitiveData)
	{
		const int32 NumFloats = Parameter.Type == EParameterType::Float ? 1 : 4;
		if (Parameter.PrimitiveDataIndex + NumFloats > FCustomPrimitiveData::NumCustomPrimitiveDataFloats)
		{
			return FString::Printf(TEXT("Primitive data index %d of parameter '%s' is out of range: a %s reads %d floats of the %d of the custom primitive data."), Parameter.PrimitiveDataIndex, *Name, *TypeName, NumFloats, FCustomPrimitiveData::NumCustomPrimitiveDataFloats);
		}
	}
	if (const UObject* Enumeration = Parameter.Enumeration)
	{
		if (!Enumeration->IsA<UEnum>() && !Enumeration->GetClass()->ImplementsInterface(UMaterialEnumerationProvider::StaticClass()))
		{
			return FString::Printf(TEXT("Enumeration '%s' of parameter '%s' is neither an enum nor a material enumeration provider."), *Enumeration->GetName(), *Name);
		}
	}
	if (const UObject* Enumeration = GetCodeEnumeration(Parameter))
	{
		return ValidateEnumeration(Expression, Parameter, Enumeration, ReplacedIndex);
	}
	return FString();
}

} // namespace UE::MaterialExpressionUMSL::Private

#endif // WITH_EDITOR

UMaterialExpressionUMSL::UMaterialExpressionUMSL(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Description = TEXT("UMSL");
	Code = TEXT("1.0");
}

#if WITH_EDITOR

FString FMaterialExpressionUMSLParameter::MakeEnumerationName(const UObject* Enumeration)
{
	using namespace UE::MaterialExpressionUMSL::Private;

	if (!Enumeration)
	{
		return FString();
	}
	const FString Name = MakeIdentifier(Enumeration->GetName());
	const bool bHasPrefix = Name.Len() > 1 && Name[0] == 'E' && (FChar::IsUpper(Name[1]) || Name[1] == '_');
	return bHasPrefix ? Name : TEXT("E") + Name;
}

void UMaterialExpressionUMSL::Build(FMaterialEmitter& Em)
{
	using namespace UE::MaterialExpressionUMSL::Private;

	// Inputs are renamed in the details panel unchecked.
	for (int32 Index = 0; Index < Inputs.Num(); ++Index)
	{
		if (const FString Error = ValidateInput(Inputs[Index], Index); !Error.IsEmpty())
		{
			UE_MIR_ERROR(Em, TEXT("%s"), *Error);
		}
	}

	// Edits validate the parameters, but an input may have been named like one since, and textures are set last.
	for (int32 Index = 0; Index < Parameters.Num(); ++Index)
	{
		const FMaterialExpressionUMSLParameter& Parameter = Parameters[Index];
		if (const FString Error = UE::MaterialExpressionUMSL::Private::ValidateParameter(*this, Parameter, Index, Em.GetShaderPlatform()); !Error.IsEmpty())
		{
			UE_MIR_ERROR(Em, TEXT("%s"), *Error);
		}
		if (Parameter.IsTexture() && !Parameter.ObjectValue)
		{
			UE_MIR_ERROR(Em, TEXT("Parameter '%s' has no default texture."), *Parameter.Name.ToString());
		}
		if (Parameter.Type == EMaterialExpressionUMSLParameterType::Font && !GetFontTexture(Cast<UFont>(Parameter.ObjectValue.Get()), Parameter.FontPage))
		{
			UE_MIR_ERROR(Em, TEXT("Parameter '%s' has no default font, or the font has no page %d."), *Parameter.Name.ToString(), Parameter.FontPage);
		}
	}
	for (int32 Index = 0; Index < MaterialCacheTags.Num(); ++Index)
	{
		if (const FString Error = ValidateMaterialCacheTag(MaterialCacheTags[Index], Index); !Error.IsEmpty())
		{
			UE_MIR_ERROR(Em, TEXT("%s"), *Error);
		}
	}

	FUMSLCompiler Compiler{ Em, Code };
	for (const UMaterialAggregate* Aggregate : GetCodeAggregates())
	{
		MIR::FValueRef Error;
		const MIR::FAggregate* Declared = Em.DeclareMaterialAggregate(Aggregate, Error);
		UE_MIR_CHECK(Em, Error);
		Compiler.DeclareAggregate(Declared);
	}
	DeclareHost(Compiler, *this);
	if (Compiler.Run())
	{
		// Every output has a value: a run leaving one unassigned fails.
		const TConstArrayView<MIR::FValueRef> ParsedOutputs = Compiler.GetOutputs();
		for (int32 Index = 0; Index < ParsedOutputs.Num(); ++Index)
		{
			Em.Output(Index, ParsedOutputs[Index]);
		}
	}

	// Flow any parse error out of the unassigned expression outputs.
	UE_MIR_CHECK(Em, Compiler.GetError());
}

void UMaterialExpressionUMSL::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(Description);
}

TArrayView<FExpressionInput*> UMaterialExpressionUMSL::GetInputsView()
{
	CachedInputs.Empty(Inputs.Num());
	CachedInputs.Reserve(Inputs.Num());
	for (int32 i = 0; i < Inputs.Num(); i++)
	{
		CachedInputs.Add(&Inputs[i].Input);
	}
	return CachedInputs;
}

FExpressionInput* UMaterialExpressionUMSL::GetInput(int32 InputIndex)
{
	if (InputIndex < Inputs.Num())
	{
		return &Inputs[InputIndex].Input;
	}
	return nullptr;
}

FName UMaterialExpressionUMSL::GetInputName(int32 InputIndex) const
{
	if (InputIndex < Inputs.Num())
	{
		return Inputs[InputIndex].Name;
	}
	return NAME_None;
}

EMaterialValueType UMaterialExpressionUMSL::GetInputValueType(int32 InputIndex)
{
	if (InputIndex < Inputs.Num())
	{
		return MaterialExpressionUMSLTypeToValueType(Inputs[InputIndex].Type);
	}
	return MCT_Unknown;
}

FString UMaterialExpressionUMSL::ValidateInput(const FMaterialExpressionUMSLInput& Input, int32 ReplacedIndex) const
{
	using namespace UE::MaterialExpressionUMSL::Private;

	if (Input.Name.IsNone())
	{
		return FString();
	}
	const FString Name = Input.Name.ToString();
	return ValidateHostName(*this, EHostNameKind::Input, FString::Printf(TEXT("Input name '%s'"), *Name), Name, ReplacedIndex);
}

void UMaterialExpressionUMSL::RemoveInput(int32 Index)
{
	if (!Inputs.IsValidIndex(Index))
	{
		return;
	}
	if (UEdGraphNode* GraphNode = GetPartial<FMaterialExpressionGraphData>().GraphNode)
	{
		// The rebuilt node moves the links of an old pin to the new pin of its name, else of its index (see
		// UMaterialGraphNode_Base::ReconstructNode). The pins of unnamed inputs are named by their order, so after Index
		// they are left to be found by their shifted index; the pin removed is broken and found by neither.
		GraphNode->Modify();
		for (UEdGraphPin* Pin : GraphNode->Pins)
		{
			if (Pin->Direction != EGPD_Input || Pin->SourceIndex < Index || Pin->SourceIndex >= Inputs.Num())
			{
				continue;
			}
			if (Pin->SourceIndex == Index)
			{
				Pin->BreakAllPinLinks();
				Pin->PinName = NAME_None;
				Pin->SourceIndex = INDEX_NONE;
				continue;
			}
			if (Inputs[Pin->SourceIndex].Name.IsNone())
			{
				Pin->PinName = NAME_None;
			}
			--Pin->SourceIndex;
		}
	}
	Inputs.RemoveAt(Index);
}

int32 UMaterialExpressionUMSL::FindParameterIndex(FName Name) const
{
	return Parameters.IndexOfByPredicate([Name](const FMaterialExpressionUMSLParameter& Parameter) { return Parameter.Name == Name; });
}

FMaterialExpressionUMSLParameter UMaterialExpressionUMSL::CompleteParameter(const FMaterialExpressionUMSLParameter& Parameter, int32 ReplacedIndex) const
{
	using namespace UE::MaterialExpressionUMSL::Private;

	FMaterialExpressionUMSLParameter Completed = Parameter;
	Completed.Id = Parameters.IsValidIndex(ReplacedIndex) ? GetParameterId(Parameters[ReplacedIndex]) : FGuid::NewGuid();

	// Whatever the sampler type the parameter replaced had, so the same parameter always completes the same.
	const UTexture* Texture = Completed.IsTexture() ? Cast<UTexture>(Completed.ObjectValue.Get()) : nullptr;
	FString SamplerError;
	if (Texture && !MaterialExpressionUtils::VerifySamplerType(GMaxRHIShaderPlatform, nullptr, Texture, Completed.SamplerType, SamplerError))
	{
		Completed.SamplerType = UE::Textures::GetSamplerTypeForTexture(Texture);
	}
	return Completed;
}

FString UMaterialExpressionUMSL::ValidateParameter(const FMaterialExpressionUMSLParameter& Parameter, int32 ReplacedIndex) const
{
	// Edits validate for the platform of the editor; the translation for its own (see Build).
	return UE::MaterialExpressionUMSL::Private::ValidateParameter(*this, Parameter, ReplacedIndex, GMaxRHIShaderPlatform);
}

int32 UMaterialExpressionUMSL::FindMaterialCacheTagIndex(FName Name) const
{
	return MaterialCacheTags.IndexOfByPredicate([Name](const FMaterialExpressionUMSLMaterialCacheTag& Tag) { return Tag.Name == Name; });
}

FString UMaterialExpressionUMSL::ValidateMaterialCacheTag(const FMaterialExpressionUMSLMaterialCacheTag& Tag, int32 ReplacedIndex) const
{
	using namespace UE::MaterialExpressionUMSL::Private;

	if (Tag.Name.IsNone())
	{
		return TEXT("Material cache tags must have a name.");
	}
	const FString Name = Tag.Name.ToString();
	return ValidateHostName(*this, EHostNameKind::MaterialCacheTag, FString::Printf(TEXT("Material cache tag name '%s'"), *Name), Name, ReplacedIndex);
}

void UMaterialExpressionUMSL::SortParametersByGroup()
{
	TArray<FMaterialExpressionUMSLParameter> Sorted;
	Sorted.Reserve(Parameters.Num());
	TSet<FName> EmittedGroups;
	for (const FMaterialExpressionUMSLParameter& Parameter : Parameters)
	{
		if (Parameter.Group.IsNone())
		{
			Sorted.Add(Parameter);
		}
		else if (!EmittedGroups.Contains(Parameter.Group))
		{
			EmittedGroups.Add(Parameter.Group);
			for (const FMaterialExpressionUMSLParameter& Member : Parameters)
			{
				if (Member.Group == Parameter.Group)
				{
					Sorted.Add(Member);
				}
			}
		}
	}
	Parameters = MoveTemp(Sorted);
}

// The metadata of the parameter at Index of Expression, as the material lists it.
static FMaterialParameterMetadata MakeInnerParameterMetadata(const UMaterialExpressionUMSL& Expression, int32 Index)
{
	const FMaterialExpressionUMSLParameter& Parameter = Expression.Parameters[Index];
	FMaterialParameterMetadata Meta = UE::MaterialExpressionUMSL::Private::MakeParameterMetadata(Parameter);
	Meta.ExpressionGuid = Expression.GetParameterGuid(Parameter);

	// Material instances list the parameters in the order of the list.
	Meta.SortPriority = Index;
	return Meta;
}

void UMaterialExpressionUMSL::GetInnerParameters(TArray<TPair<FName, FMaterialParameterMetadata>>& OutParameters) const
{
	for (int32 Index = 0; Index < Parameters.Num(); ++Index)
	{
		OutParameters.Emplace(Parameters[Index].Name, MakeInnerParameterMetadata(*this, Index));
	}
}

bool UMaterialExpressionUMSL::GetInnerParameter(const FGuid& Guid, FName* OutName, FMaterialParameterMetadata* OutMeta) const
{
	const int32 Index = Parameters.IndexOfByPredicate([this, &Guid](const FMaterialExpressionUMSLParameter& Parameter) { return GetParameterGuid(Parameter) == Guid; });
	if (Index == INDEX_NONE)
	{
		return false;
	}
	if (OutName)
	{
		*OutName = Parameters[Index].Name;
	}
	if (OutMeta)
	{
		*OutMeta = MakeInnerParameterMetadata(*this, Index);
	}
	return true;
}

bool UMaterialExpressionUMSL::SetParameterValue(const FName& Name, const FMaterialParameterMetadata& Meta, EMaterialExpressionSetParameterValueFlags Flags)
{
	using namespace UE::MaterialExpressionUMSL::Private;

	const int32 Index = FindParameterIndex(Name);
	if (Index == INDEX_NONE || !SetParameterValueFromMetadata(Parameters[Index], Meta))
	{
		return false;
	}

	// The position of the parameter in the list is its sort priority, so only the group is assigned. The parameter joins
	// the others of its new group, as the parameters of a group are contiguous.
	if (EnumHasAnyFlags(Flags, EMaterialExpressionSetParameterValueFlags::AssignGroupAndSortPriority) && Parameters[Index].Group != Meta.Group)
	{
		Parameters[Index].Group = Meta.Group;
		SortParametersByGroup();
	}

	if (EnumHasAnyFlags(Flags, EMaterialExpressionSetParameterValueFlags::SendPostEditChangeProperty))
	{
		FPropertyChangedEvent Event(FindFProperty<FProperty>(StaticClass(), GET_MEMBER_NAME_CHECKED(UMaterialExpressionUMSL, Parameters)));
		PostEditChangeProperty(Event);
	}
	return true;
}

void UMaterialExpressionUMSL::GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex)
{
	// Registers the profiles of the ToonProfile parameters, whose IDs the outputs may hold, like a Substrate Toon Profile
	// Parameter expression.
	for (const FMaterialExpressionUMSLParameter& Parameter : Parameters)
	{
		if (Parameter.Type == EMaterialExpressionUMSLParameterType::ToonProfile)
		{
			SubstrateMaterialInfo.AddToonProfile(Cast<UToonProfile>(Parameter.ObjectValue.Get()), Parameter.Name);
		}
	}
}

UMaterialExpression::ReferencedTextureArray UMaterialExpressionUMSL::GetReferencedTextures() const
{
	using namespace UE::MaterialExpressionUMSL::Private;

	ReferencedTextureArray Textures;
	for (const FMaterialExpressionUMSLParameter& Parameter : Parameters)
	{
		UObject* Texture = nullptr;
		switch (Parameter.Type)
		{
			case EMaterialExpressionUMSLParameterType::Font:
				Texture = GetFontTexture(Cast<UFont>(Parameter.ObjectValue.Get()), Parameter.FontPage);
				break;

			case EMaterialExpressionUMSLParameterType::CurveAtlasRow:
				Texture = Parameter.Atlas;
				break;

			case EMaterialExpressionUMSLParameterType::RuntimeVirtualTexture:
			case EMaterialExpressionUMSLParameterType::SparseVolumeTexture:
				Texture = Parameter.ObjectValue;
				break;

			default:
				Texture = Parameter.IsTexture() ? Parameter.ObjectValue.Get() : nullptr;
				break;
		}
		if (Texture)
		{
			Textures.Add(Texture);
		}
	}
	return Textures;
}

void UMaterialExpressionUMSL::GetTexturesForceMaterialRecompile(TArray<UTexture*>& Textures) const
{
	for (UObject* Object : GetReferencedTextures())
	{
		if (UTexture* Texture = Cast<UTexture>(Object))
		{
			Textures.AddUnique(Texture);
		}
	}
}

uint64 UMaterialExpressionUMSL::GetTexturesForceMaterialRecompileHash() const
{
	using namespace UE::MaterialExpressionUMSL::Private;

	// What the translation bakes of the assets of the parameters: the compile relevant state of the textures, the row of
	// each curve in its atlas, like a Curve Atlas Row Parameter expression, and the entries of the enumerations the code
	// reads as enums.
	FXxHash64Builder Builder;
	bool bHashed = false;
	for (UObject* Object : GetReferencedTextures())
	{
		if (const uint64 TextureHash = UE::Textures::GetTextureCompileRelevantStateHash(Cast<UTexture>(Object)))
		{
			Builder.Update(&TextureHash, sizeof(TextureHash));
			bHashed = true;
		}
	}
	for (const FMaterialExpressionUMSLParameter& Parameter : Parameters)
	{
		if (Parameter.Type == EMaterialExpressionUMSLParameterType::CurveAtlasRow)
		{
			const int32 Row = GetCurveAtlasRow(Parameter);
			Builder.Update(&Row, sizeof(Row));
			bHashed = true;
		}
		for (const TPair<FString, double>& Entry : GetEnumerationEntries(GetCodeEnumeration(Parameter)))
		{
			Builder.Update(*Entry.Key, Entry.Key.Len() * sizeof(TCHAR));
			Builder.Update(&Entry.Value, sizeof(Entry.Value));
			bHashed = true;
		}
	}

	// Like the other expressions, nothing to hash is 0.
	return bHashed ? Builder.Finalize().Hash : 0;
}

// Adds to Expressions a new transient expression of the given type, an object of Outer.
template<typename ExpressionType>
static ExpressionType* AddEquivalentExpression(UMaterialExpressionUMSL& Outer, TArray<TObjectPtr<UMaterialExpression>>& Expressions)
{
	ExpressionType* Expression = NewObject<ExpressionType>(&Outer, NAME_None, RF_Transient);
	Expressions.Add(Expression);
	return Expression;
}

TConstArrayView<TObjectPtr<UMaterialExpression>> UMaterialExpressionUMSL::GetEquivalentExpressions() const
{
	TArray<const UMaterialCacheVirtualTextureTag*> Tags;
	for (const FMaterialExpressionUMSLMaterialCacheTag& Tag : MaterialCacheTags)
	{
		Tags.Add(Tag.Tag);
	}
	if (Code.Equals(EquivalentExpressionsCode, ESearchCase::CaseSensitive) && Tags == EquivalentExpressionsTags)
	{
		return EquivalentExpressions;
	}
	EquivalentExpressionsCode = Code;
	EquivalentExpressionsTags = MoveTemp(Tags);
	EquivalentExpressions.Reset();

	// The equivalent expressions are transient objects of the expression, which only the analysis of the material reads.
	UMaterialExpressionUMSL& Outer = const_cast<UMaterialExpressionUMSL&>(*this);

	// The shaders of the material are laid out before its code is translated, so the compiler tells what the code uses from
	// its tokens (see GetUMSLCodeUsage): the material attributes it may set, and what the builtins it names read.
	const FUMSLCodeUsage Usage = GetUMSLCodeUsage(Code);

	// The attributes the code may set, like a Set Material Attributes expression setting them from this expression.
	if (!Usage.AssignedMaterialAttributes.IsEmpty())
	{
		UMaterialExpressionSetMaterialAttributes* SetAttributes = AddEquivalentExpression<UMaterialExpressionSetMaterialAttributes>(Outer, EquivalentExpressions);
		const TArray<FMaterialAggregateAttribute>& Attributes = MaterialAttributesAggregate::Get()->Attributes;
		for (const int32 AttributeIndex : Usage.AssignedMaterialAttributes)
		{
			const EMaterialProperty Property = MaterialAttributesAggregate::AttributeIndexToMaterialProperty(AttributeIndex);
			SetAttributes->AttributeSetTypes.Add(Property != MP_CustomOutput ? FMaterialAttributeDefinitionMap::GetID(Property) : FMaterialAttributeDefinitionMap::GetCustomAttributeID(Attributes[AttributeIndex].Name.ToString()));
			SetAttributes->Inputs.AddDefaulted_GetRef().Expression = &Outer;
		}
	}

	// The caches the code may sample, like a Material Cache expression sampling each tag, at a world position through the
	// field the shaded primitive binds automatically when the code samples one so.
	const bool bAutoBindsField = EnumHasAnyFlags(Usage.Builtins, EUMSLBuiltinUsage::MaterialCacheAutoField);
	for (const FMaterialExpressionUMSLMaterialCacheTag& Tag : MaterialCacheTags)
	{
		UMaterialExpressionMaterialCache* Sample = AddEquivalentExpression<UMaterialExpressionMaterialCache>(Outer, EquivalentExpressions);
		Sample->Tag = Tag.Tag;
		Sample->SampleMode = bAutoBindsField ? EMaterialCacheSampleMode::Position : EMaterialCacheSampleMode::UV;
		Sample->SampleSource = bAutoBindsField ? EMaterialCacheSampleSource::Field : EMaterialCacheSampleSource::Primitive;
		Sample->BindMode = bAutoBindsField ? EMaterialCacheFieldBindMode::Auto : EMaterialCacheFieldBindMode::Parameter;
	}

	// What the builtins read, like the expressions reading the same.
	if (EnumHasAnyFlags(Usage.Builtins, EUMSLBuiltinUsage::VertexInterpolator))
	{
		AddEquivalentExpression<UMaterialExpressionVertexInterpolator>(Outer, EquivalentExpressions);
	}
	if (EnumHasAnyFlags(Usage.Builtins, EUMSLBuiltinUsage::PerInstanceRandom))
	{
		AddEquivalentExpression<UMaterialExpressionPerInstanceRandom>(Outer, EquivalentExpressions);
	}
	if (EnumHasAnyFlags(Usage.Builtins, EUMSLBuiltinUsage::PerInstanceCustomData))
	{
		AddEquivalentExpression<UMaterialExpressionPerInstanceCustomData>(Outer, EquivalentExpressions);
	}
	if (EnumHasAnyFlags(Usage.Builtins, EUMSLBuiltinUsage::SceneColor))
	{
		AddEquivalentExpression<UMaterialExpressionSceneColor>(Outer, EquivalentExpressions);
	}
	if (EnumHasAnyFlags(Usage.Builtins, EUMSLBuiltinUsage::WorldPosition))
	{
		AddEquivalentExpression<UMaterialExpressionWorldPosition>(Outer, EquivalentExpressions);
	}
	return EquivalentExpressions;
}

FGuid UMaterialExpressionUMSL::GetParameterGuid(const FMaterialExpressionUMSLParameter& Parameter) const
{
	// Pasting or copying the expression gives it a new GUID, so the copies of its parameters get new ones too.
	return FGuid::Combine(MaterialExpressionGuid, UE::MaterialExpressionUMSL::Private::GetParameterId(Parameter));
}

TArray<const UMaterialAggregate*> UMaterialExpressionUMSL::GetCodeAggregates()
{
	return { MaterialAttributesAggregate::Get() };
}

namespace UE::MaterialExpressionUMSL::Private
{

// Type, spelled like the code spells it, e.g. float3 or UE::FCurveAtlasRow.
static FString SpellCodeType(MIR::FType Type)
{
	return FUMSLType(Type).GetSpelling();
}

// The type the code reads an input of type Type as, spelled like the code spells it; empty if any.
static FString GetCodeTypeName(EMaterialExpressionUMSLType Type)
{
	if (Type == EMaterialExpressionUMSLType::MaterialAttributes)
	{
		return FUMSLCompiler::GetAggregateTypeName(MaterialAttributesAggregate::Get()->GetFName());
	}
	const MIR::FType ValueType = GetValueType(Type);
	return ValueType.IsVoid() ? FString() : SpellCodeType(ValueType);
}

// The type of the values the code reads a parameter of type Type as; void if it has none.
static MIR::FType GetParameterValueType(EMaterialExpressionUMSLParameterType Type)
{
	using EType = EMaterialExpressionUMSLParameterType;
	switch (Type)
	{
		case EType::Float:                 return MIR::FType::MakeFloatScalar();
		case EType::Float2:                return MIR::FType::MakeFloatVector(2);
		case EType::Float3:                return MIR::FType::MakeFloatVector(3);
		case EType::Float4:                return MIR::FType::MakeFloatVector(4);
		case EType::Double:                return MIR::FType::MakeDoubleScalar();
		case EType::Double2:               return MIR::FType::MakeDoubleVector(2);
		case EType::Double3:               return MIR::FType::MakeDoubleVector(3);
		case EType::Double4:               return MIR::FType::MakeDoubleVector(4);
		case EType::Bool:                  return MIR::FType::MakeBoolScalar();
		case EType::ChannelMask:           return MIR::FType::MakeFloatVector(4);
		case EType::ComponentMask:         return MIR::FType::MakeBoolVector(4);
		case EType::Texture2D:             return MIR::FType::MakeTexture2D();
		case EType::TextureCube:           return MIR::FType::MakeTextureCube();
		case EType::Texture2DArray:        return MIR::FType::MakeTexture2DArray();
		case EType::TextureCubeArray:      return MIR::FType::MakeTextureCubeArray();
		case EType::Texture3D:             return MIR::FType::MakeTexture3D();
		case EType::VirtualTexture:        return MaterialTranslation::GetVirtualTextureType();
		case EType::TextureExternal:       return MIR::FType::MakeTextureExternal();
		case EType::Font:                  return MIR::FType::MakeTexture2D();
		case EType::CurveAtlasRow:         return MaterialTranslation::GetObjectType(EMaterialObject::CurveAtlasRow);
		case EType::RuntimeVirtualTexture: return MaterialTranslation::GetObjectType(EMaterialObject::RuntimeVirtualTexture);
		case EType::SparseVolumeTexture:   return MIR::FType::MakeSparseVolumeTexture();
		case EType::TextureCollection:     return MIR::FType::MakeTextureCollection();
		case EType::ParameterCollection:   return MaterialTranslation::GetObjectType(EMaterialObject::ParameterCollection);
		case EType::MaterialCacheField:    return MaterialTranslation::GetMaterialCacheFieldType();
		default:                           return MIR::FType::MakeVoid();
	}
}

// The type the code reads a parameter of type Type as, spelled like the code spells it; empty if it has none.
static FString GetCodeTypeName(EMaterialExpressionUMSLParameterType Type)
{
	const MIR::FType ValueType = GetParameterValueType(Type);
	return ValueType.IsVoid() ? FString() : SpellCodeType(ValueType);
}

// The type of a material cache attribute in the samples of a tag, spelled like the code spells it.
static FString GetCodeTypeName(EMaterialCacheAttribute Attribute)
{
	switch (GetMaterialCacheAttributeValueType(Attribute))
	{
		case MCT_Float2: return SpellCodeType(MIR::FType::MakeFloatVector(2));
		case MCT_Float3: return SpellCodeType(MIR::FType::MakeFloatVector(3));
		case MCT_Float4: return SpellCodeType(MIR::FType::MakeFloatVector(4));
		default:         return SpellCodeType(MIR::FType::MakeFloatScalar());
	}
}

// A completion named Name, of type TypeName, declared as "TypeName Name".
static FUMSLCompletion MakeTypedCompletion(const FString& Name, const FString& TypeName)
{
	return { .Name = Name, .Declaration = FString::Printf(TEXT("%s %s"), *TypeName, *Name), .TypeName = TypeName };
}

} // namespace UE::MaterialExpressionUMSL::Private

FUMSLCompletionHost UMaterialExpressionUMSL::GetCompletionHost() const
{
	using namespace UE::MaterialExpressionUMSL::Private;

	FUMSLCompletionHost Host;
	Host.Aggregates = GetCodeAggregates();

	for (const FMaterialExpressionUMSLInput& Input : Inputs)
	{
		if (!Input.Name.IsNone())
		{
			const FString TypeName = GetCodeTypeName(Input.Type);
			Host.Values.Add({ .Name = Input.Name.ToString(), .Declaration = FString::Printf(TEXT("input %s %s"), TypeName.IsEmpty() ? TEXT("auto") : *TypeName, *Input.Name.ToString()), .TypeName = TypeName });
		}
	}

	for (const FParameter& Parameter : Parameters)
	{
		if (Parameter.Name.IsNone())
		{
			continue;
		}
		const FString Name = Parameter.Name.ToString();
		FUMSLCompletion Value = MakeTypedCompletion(Name, GetCodeTypeName(Parameter.Type));
		Value.Declaration = TEXT("parameter ") + Value.Declaration;

		// An enumeration parameter reads as its enum, whose values the host declares.
		if (const UObject* Enumeration = GetCodeEnumeration(Parameter))
		{
			const FString EnumName = GetEnumerationName(Parameter);
			Value.TypeName = EnumName;
			Value.Declaration = FString::Printf(TEXT("parameter %s %s"), *EnumName, *Name);
			if (!Host.Types.ContainsByPredicate([&EnumName](const FUMSLCompletionType& Type) { return Type.Completion.Name == EnumName; }))
			{
				FUMSLCompletionType& Enum = Host.Types.AddDefaulted_GetRef();
				Enum.bEnum = true;
				TArray<FString> ValueNames;
				for (const TPair<FString, double>& Entry : GetEnumerationEntries(Enumeration))
				{
					Enum.Members.Add({ .Name = Entry.Key, .Declaration = FString::Printf(TEXT("%s::%s"), *EnumName, *Entry.Key), .TypeName = EnumName });
					ValueNames.Add(Entry.Key);
				}
				Enum.Completion = { .Name = EnumName, .Declaration = FString::Printf(TEXT("enum %s { %s }"), *EnumName, *FString::Join(ValueNames, TEXT(", "))) };
			}
		}

		// The channel names read like a swizzle of the vector, or of the samples of the texture.
		if (Parameter.SupportsChannelNames())
		{
			const int32 NumChannels = Parameter.IsTexture() ? 4 : Parameter.GetNumFloatComponents();
			TArray<FUMSLCompletion> Channels;
			for (int32 Channel = 0; Channel < NumChannels; ++Channel)
			{
				const FString ChannelName = GetChannelName(Parameter.ChannelNames, Channel);
				if (!ChannelName.IsEmpty())
				{
					Channels.Add(MakeTypedCompletion(ChannelName, SpellCodeType(MIR::FType::MakeFloatScalar())));
				}
			}
			if (!Parameter.IsTexture())
			{
				Value.Members = MoveTemp(Channels);
			}
			else if (!Channels.IsEmpty())
			{
				Value.SampleTypeName = FString::Printf(TEXT("%s (%s)"), *SpellCodeType(MIR::FType::MakeFloatVector(4)), *Name);
				Host.Types.Add({ .Completion = { .Name = Value.SampleTypeName }, .Members = MoveTemp(Channels) });
			}
		}

		// A parameter collection reads its parameters by name.
		if (const UMaterialParameterCollection* Collection = Parameter.Type == EParameterType::ParameterCollection ? Cast<UMaterialParameterCollection>(Parameter.ObjectValue.Get()) : nullptr)
		{
			for (const FCollectionScalarParameter& Scalar : Collection->ScalarParameters)
			{
				Value.Members.Add(MakeTypedCompletion(Scalar.ParameterName.ToString(), SpellCodeType(MIR::FType::MakeFloatScalar())));
			}
			for (const FCollectionVectorParameter& Vector : Collection->VectorParameters)
			{
				Value.Members.Add(MakeTypedCompletion(Vector.ParameterName.ToString(), SpellCodeType(MIR::FType::MakeFloatVector(4))));
			}
		}
		Host.Values.Add(MoveTemp(Value));
	}

	// The samples of a tag hold its attributes, and the geometric normal when it stores a world space normal.
	for (const FMaterialExpressionUMSLMaterialCacheTag& Tag : MaterialCacheTags)
	{
		if (Tag.Name.IsNone())
		{
			continue;
		}
		const FString Name = Tag.Name.ToString();
		TArray<FMaterialCacheAttributeDecl> Attributes;
		FMaterialCacheTagLayout Layout;
		UMaterialCacheVirtualTextureTag::GetLayout(Tag.Tag.Get(), Attributes, Layout);
		FUMSLCompletionType Sample{ .Completion = { .Name = FString::Printf(TEXT("sample of %s"), *Name) } };
		for (const FMaterialCacheAttributeDecl& Attribute : Attributes)
		{
			Sample.Members.Add(MakeTypedCompletion(Attribute.Name.ToString(), GetCodeTypeName(Attribute.Attribute)));
		}
		if (HasMaterialCacheGeometricNormal(Layout))
		{
			Sample.Members.Add(MakeTypedCompletion(TEXT("GeometricNormal"), SpellCodeType(MIR::FType::MakeFloatVector(3))));
		}
		Host.Values.Add({ .Name = Name, .Declaration = FString::Printf(TEXT("material cache tag %s"), *Name), .TypeName = SpellCodeType(MaterialTranslation::GetObjectType(EMaterialObject::MaterialCacheTag)), .SampleTypeName = Sample.Completion.Name });
		Host.Types.Add(MoveTemp(Sample));
	}
	return Host;
}

bool UMaterialExpressionUMSL::MatchesSearchQuery(const TCHAR* SearchQuery)
{
	// Like a parameter expression, by the names of its parameters.
	const bool bMatchesParameter = Parameters.ContainsByPredicate([SearchQuery](const FMaterialExpressionUMSLParameter& Parameter)
	{
		return Parameter.Name.ToString().Contains(SearchQuery);
	});
	return bMatchesParameter || Super::MatchesSearchQuery(SearchQuery);
}

void UMaterialExpressionUMSL::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	FProperty* PropertyThatChanged = PropertyChangedEvent.Property;
	if (PropertyThatChanged && PropertyThatChanged->GetFName() == GET_MEMBER_NAME_CHECKED(FMaterialExpressionUMSLInput, Name))
	{
		for (FMaterialExpressionUMSLInput& Input : Inputs)
		{
			FString InputName = Input.Name.ToString();
			if (InputName.ReplaceInline(TEXT(" "), TEXT("")) > 0)
			{
				Input.Name = *InputName;
			}
		}
	}

	const FName PropertyName = PropertyChangedEvent.GetMemberPropertyName();
	if (PropertyName == GET_MEMBER_NAME_CHECKED(ThisClass, Inputs)
		|| PropertyName == GET_MEMBER_NAME_CHECKED(ThisClass, NumOutputs))
	{
		if (UEdGraphNode* GraphNode = GetPartial<FMaterialExpressionGraphData>().GraphNode)
		{
			GraphNode->ReconstructNode();
		}
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

int32 UMaterialExpressionUMSL::GetWidth() const
{
	return 240 + (ME_STD_BORDER * 2);
}

TArray<FExpressionOutput>& UMaterialExpressionUMSL::GetOutputs()
{
	while (Outputs.Num() < NumOutputs)
	{
		Outputs.Add(FExpressionOutput(TEXT("")));
	}
	Outputs.SetNum(NumOutputs);
	return Outputs;
}

EMaterialValueType UMaterialExpressionUMSL::GetOutputValueType(int32 OutputIndex)
{
	return MCT_Unknown;
}

bool UMaterialExpressionUMSL::CanDeletePin(EEdGraphPinDirection PinDirection, int32 PinIndex) const
{
	return PinDirection == EEdGraphPinDirection::EGPD_Input ? Inputs.IsValidIndex(PinIndex) : NumOutputs > 1;
}

void UMaterialExpressionUMSL::DeletePin(EEdGraphPinDirection PinDirection, int32 PinIndex)
{
	if (PinDirection == EEdGraphPinDirection::EGPD_Input)
	{
		RemoveInput(PinIndex);
	}
	else if (NumOutputs > 1)
	{
		--NumOutputs;
	}

	if (UEdGraphNode* GraphNode = GetPartial<FMaterialExpressionGraphData>().GraphNode)
	{
		GraphNode->ReconstructNode();
	}
}

#endif // WITH_EDITOR
