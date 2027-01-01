// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "UObject/ObjectMacros.h"
#include "MaterialExpressionIO.h"
#include "MaterialValueType.h"
#include "Engine/EngineTypes.h"
#include "Materials/MaterialExpression.h"
#include "Materials/MaterialExpressionChannelMaskParameterColor.h"
#include "Materials/MaterialExpressionScalarParameter.h"
#include "Materials/MaterialParameters.h"
#include "MaterialExpressionUMSL.generated.h"

struct FPropertyChangedEvent;
class UCurveLinearColor;
class UCurveLinearColorAtlas;
class UMaterial;
class UMaterialAggregate;
class UMaterialCacheVirtualTextureTag;
class UTexture;

/** Type of a UMSL expression input, Unknown to take the type of the value connected. */
UENUM(BlueprintType)
enum class EMaterialExpressionUMSLType : uint8
{
	Unknown,

	Bool1,
	Bool2,
	Bool3,
	Bool4,
	
	UInt1,
	UInt2,
	UInt3,
	UInt4,

	Float1,
	Float2,
	Float3,
	Float4,
	
	Double1,
	Double2,
	Double3,
	Double4,

	MaterialAttributes,

	Texture,           // Generic texture: accepts any texture type.
	Texture2D,
	TextureCube,
	Texture2DArray,
	TextureCubeArray,
	Texture3D,
	TextureExternal,
	VirtualTexture,
	MeshPaintVirtualTexture
};

/** An input pin of a UMSL expression. The code reads its value by its name, or as in[i]. */
USTRUCT(BlueprintType)
struct FMaterialExpressionUMSLInput
{
	GENERATED_USTRUCT_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category=UMSLInput)
	FName Name;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category=UMSLInput)
	EMaterialExpressionUMSLType Type = EMaterialExpressionUMSLType::Unknown;

	UPROPERTY()
	FExpressionInput Input;
};

/**
 * Type of a UMSL expression parameter, named like the type of the value its code reads. The code calls the
 * methods of CurveAtlasRow and RuntimeVirtualTexture parameters, which have no value.
 */
UENUM(BlueprintType)
enum class EMaterialExpressionUMSLParameterType : uint8
{
	/** A Scalar material parameter. */
	Float UMETA(DisplayName = "float"),

	/** A Vector material parameter, of which the code reads the first two components. */
	Float2 UMETA(DisplayName = "float2"),

	/** A Vector material parameter, of which the code reads the first three components. */
	Float3 UMETA(DisplayName = "float3"),

	/** A Vector material parameter. */
	Float4 UMETA(DisplayName = "float4"),

	/** A Double Vector material parameter, of which the code reads the first component. */
	Double UMETA(DisplayName = "double"),

	/** A Double Vector material parameter, of which the code reads the first two components. */
	Double2 UMETA(DisplayName = "double2"),

	/** A Double Vector material parameter, of which the code reads the first three components. */
	Double3 UMETA(DisplayName = "double3"),

	/** A Double Vector material parameter. */
	Double4 UMETA(DisplayName = "double4"),

	/** A static switch when Static is set, a dynamic switch otherwise. */
	Bool UMETA(DisplayName = "bool"),

	/** A Vector material parameter material instances edit as a channel. The code reads a float4 of 1 in the channel and 0 in the others. */
	ChannelMask UMETA(DisplayName = "Channel Mask"),

	/** A Static Component Mask material parameter. The code reads a bool4, resolved at translate time. */
	ComponentMask UMETA(DisplayName = "Component Mask"),

	Texture2D,
	TextureCube,
	Texture2DArray,
	TextureCubeArray,
	Texture3D,
	VirtualTexture,
	TextureExternal,

	/** A Font material parameter. The code samples the page of the font like a Texture2D. */
	Font,

	/** A Scalar material parameter selecting the row of a curve in a curve atlas. The code samples the curve, e.g. 'Gradient.Sample(Time)'. */
	CurveAtlasRow UMETA(DisplayName = "Curve Atlas Row"),

	/** The code samples the texture at a UV or a world position, e.g. 'Landscape.Sample(UV).BaseColor'. */
	RuntimeVirtualTexture UMETA(DisplayName = "Runtime Virtual Texture"),

	/** The code samples the texture, e.g. 'Smoke.Sample(UVW).AttributesA'. */
	SparseVolumeTexture UMETA(DisplayName = "Sparse Volume Texture"),

	/** The code reads its textures by index, e.g. 'Decals[i]' or 'TextureCube(Decals[i])', and their number, 'Decals.Count'. */
	TextureCollection UMETA(DisplayName = "Texture Collection"),

	/** A material parameter collection, of which the code reads the parameters by name, e.g. 'Weather.WindSpeed'. */
	ParameterCollection UMETA(DisplayName = "Parameter Collection"),

	/** The code reads the ID of the profile, which Substrate toon BSDFs take. */
	ToonProfile UMETA(DisplayName = "Toon Profile"),

	/** The code reads the field, a source the material cache tags of the expression sample through, e.g. 'Surface.SampleWorld(UE::Position(), Field)'. */
	MaterialCacheField UMETA(DisplayName = "Material Cache Field"),
};

/**
 * A material parameter of a UMSL expression. The code of the expression reads its value by its name, like the
 * value of an input, e.g. 'Tint.rgb * Speed'. Each field applies to the types its comment names, and is ignored for
 * the others.
 */
USTRUCT(BlueprintType)
struct FMaterialExpressionUMSLParameter
{
	GENERATED_BODY()

	/** Name of the material parameter, and identifier the code reads its value by. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = Parameter)
	FName Name;

	/**
	 * Identifies the parameter in its expression, and is kept when it is renamed, so material instances keep their values
	 * of it (see UMaterialExpressionUMSL::GetParameterGuid). Assigned when the parameter is added; a parameter
	 * without one is identified by its name.
	 */
	UPROPERTY()
	FGuid Id;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = Parameter)
	EMaterialExpressionUMSLParameterType Type = EMaterialExpressionUMSLParameterType::Float;

	/** Description material instances show for the parameter. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = Parameter, meta = (MultiLine = true))
	FString Description;

	/** Group material instances list the parameter under, or None. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = Parameter)
	FName Group;

	/** Precision of the value the code reads (see SupportsPrecision). Requires a platform with half precision support. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = Parameter)
	EMaterialExpressionPrecision Precision = EMaterialExpressionPrecision::Default;

	/** Bool: whether it is a static switch, resolved at translate time, rather than a dynamic one. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = Parameter, meta = (DisplayName = "Static"))
	bool bStatic = false;

	/** Float. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = Parameter, meta = (DisplayName = "Default Value"))
	float ScalarValue = 0.0f;

	/** Float2, Float3 and Float4, in its first two, three or four components. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = Parameter, meta = (DisplayName = "Default Value"))
	FLinearColor VectorValue = FLinearColor::White;

	/** Double, Double2, Double3 and Double4, in its first one to four components. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = Parameter, meta = (DisplayName = "Default Value"))
	FVector4 DoubleVectorValue = FVector4(0.0, 0.0, 0.0, 0.0);

	/** Bool. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = Parameter, meta = (DisplayName = "Default Value"))
	bool bBoolValue = false;

	/** ChannelMask: the channel whose component is 1. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = Parameter, meta = (DisplayName = "Default Value"))
	TEnumAsByte<EChannelMaskParameterColor::Type> MaskChannel = EChannelMaskParameterColor::Red;

	/** ComponentMask: whether the R, G, B and A components are set. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = Parameter, meta = (DisplayName = "R"))
	bool bComponentMaskR = false;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = Parameter, meta = (DisplayName = "G"))
	bool bComponentMaskG = false;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = Parameter, meta = (DisplayName = "B"))
	bool bComponentMaskB = false;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = Parameter, meta = (DisplayName = "A"))
	bool bComponentMaskA = false;

	/**
	 * Texture types, Font, RuntimeVirtualTexture, SparseVolumeTexture, TextureCollection, ParameterCollection,
	 * ToonProfile and MaterialCacheField: the asset, of the class of the type (see GetObjectValueClass). Required for
	 * the texture types and Font.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = Parameter, meta = (DisplayName = "Default Value"))
	TObjectPtr<UObject> ObjectValue;

	/** Font: the page of the font the code samples. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = Parameter, meta = (ClampMin = "0"))
	int32 FontPage = 0;

	/** CurveAtlasRow: the atlas, and the curve of it whose row is the value of the parameter. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = Parameter)
	TObjectPtr<UCurveLinearColorAtlas> Atlas;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = Parameter)
	TObjectPtr<UCurveLinearColor> Curve;

	/** Texture types: how the code samples the texture, which must suit it. Set from the texture when the texture changes. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = Parameter)
	TEnumAsByte<EMaterialSamplerType> SamplerType = SAMPLERTYPE_Color;

	/**
	 * Float2, Float3, Float4 and texture types: names material instances show for the channels, which the code can also
	 * read them by, from the parameter or its samples, e.g. Color.Hue for Color.r. Identifiers that don't read as a swizzle.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = Parameter)
	FParameterChannelNames ChannelNames;

	/** Float: the widget material instances edit the value with. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = Parameter)
	EMaterialScalarParameterControlType ControlType = EMaterialScalarParameterControlType::Numeric;

	/** Float with the Numeric control: the range of the slider, used when SliderMax is greater than SliderMin. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = Parameter)
	float SliderMin = 0.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = Parameter)
	float SliderMax = 1.0f;

	/**
	 * Float with the Enumeration control: a UEnum or a material enumeration provider, whose entries the value takes.
	 * A reference, unlike the soft one of a Scalar Parameter expression: the code reads its entries, so it is loaded with
	 * the expression.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = Parameter, meta = (AllowedClasses = "/Script/CoreUObject.Enum, /Script/Engine.MaterialEnumerationProvider"))
	TObjectPtr<UObject> Enumeration;

	/**
	 * Float with the Enumeration control: the name of the enum the code reads the value as, whose values are the entries
	 * of the enumeration, e.g. EWeather in 'Weather == EWeather::Rain'. Made from the name of the enumeration when it is
	 * set (see MakeEnumerationName), which it is when empty.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = Parameter, meta = (DisplayName = "UMSL Name"))
	FString EnumerationName;

	/** Float with the EnumerationIndex control: the index of the enumeration in the enumeration objects of the material instance. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = Parameter)
	uint8 EnumerationIndex = 0;

	/**
	 * Float, Float2, Float3, Float4 and ChannelMask: whether the value is read from the custom primitive data of the
	 * primitive, at PrimitiveDataIndex (and the next ones for vectors), rather than being a material parameter value.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = Parameter)
	bool bUseCustomPrimitiveData = false;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = Parameter)
	uint8 PrimitiveDataIndex = 0;

	/** Bool: labels material instances show for its values, instead of True and False. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = Parameter)
	FString TrueLabel;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = Parameter)
	FString FalseLabel;

#if WITH_EDITOR
	/** Number of components of float and floatN, 0 for the other types. */
	UMSL_API int32 GetNumFloatComponents() const;

	/** Number of components of double and doubleN, 0 for the other types. */
	UMSL_API int32 GetNumDoubleComponents() const;

	/** Whether the type is a texture type, which the code samples. */
	UMSL_API bool IsTexture() const;

	/** Class of the asset ObjectValue holds, for the types whose default value it is, null for the others. */
	UMSL_API UClass* GetObjectValueClass() const;

	/** Whether the value can come from the custom primitive data. */
	UMSL_API bool SupportsCustomPrimitiveData() const;

	/** Whether material instances can name the channels of the value. */
	UMSL_API bool SupportsChannelNames() const;

	/** Whether Precision applies to the value the code reads: numbers, and the samples of textures, fonts and curve atlases. */
	UMSL_API bool SupportsPrecision() const;

	/**
	 * The name of the enum the code reads a value of Enumeration as, unless renamed: its name as an identifier, prefixed
	 * with E, e.g. EWeather for Weather, EWetSand for Wet-Sand; kept if it has the prefix, e.g. EWeather or E_Weather.
	 */
	static UMSL_API FString MakeEnumerationName(const UObject* Enumeration);
#endif // WITH_EDITOR
};

/** A material cache tag the code of a UMSL expression samples caches with, e.g. 'Surface.Sample(UV).BaseColor'. */
USTRUCT(BlueprintType)
struct FMaterialExpressionUMSLMaterialCacheTag
{
	GENERATED_BODY()

	/** Identifier the code samples the caches by. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = MaterialCacheTag)
	FName Name;

	/** The values the caches hold and how they are packed. None for the default ones, like a Material Cache expression. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = MaterialCacheTag)
	TObjectPtr<UMaterialCacheVirtualTextureTag> Tag;
};

UCLASS(MinimalAPI, meta=(NewMaterialTranslator))
class UMaterialExpressionUMSL : public UMaterialExpression
{
	GENERATED_UCLASS_BODY()

	UPROPERTY(EditAnywhere, Category=MaterialExpressionUMSL, meta=(MultiLine=true))
	FString Code;

	UPROPERTY(EditAnywhere, Category=MaterialExpressionUMSL)
	FString Description;

	UPROPERTY(EditAnywhere, Category=MaterialExpressionUMSL)
	TArray<FMaterialExpressionUMSLInput> Inputs;

	UPROPERTY(EditAnywhere, Category=MaterialExpressionUMSL, meta=(ClampMin=1))
	int32 NumOutputs = 1;

	/**
	 * The material parameters of the expression, in the order material instances list them, those of a group
	 * contiguous (see SortParametersByGroup). Edited through UMaterialUMSLEditingLibrary, which validates the edits
	 * (see ValidateParameter) and completes the parameters (see CompleteParameter).
	 */
	UPROPERTY()
	TArray<FMaterialExpressionUMSLParameter> Parameters;

	/** The material cache tags the code samples caches with, by their names. Unlike parameters, material instances can't override them. */
	UPROPERTY(EditAnywhere, Category = "Material Cache Tags")
	TArray<FMaterialExpressionUMSLMaterialCacheTag> MaterialCacheTags;

	UPROPERTY()
	bool ShowCode = true;

#if WITH_EDITOR
	/**
	 * Returns why Input can't be an input of the expression, or an empty string. It may have no name, for an input the
	 * code reads as in[i] only. Otherwise its name must be an identifier reserved by neither the language, a parameter
	 * nor a material cache tag, and used by no other input but the one at ReplacedIndex, which Input replaces.
	 */
	UMSL_API FString ValidateInput(const FMaterialExpressionUMSLInput& Input, int32 ReplacedIndex = INDEX_NONE) const;

	/**
	 * Removes the input at Index, without rebuilding the graph node. In a graph, the links of its pin are broken first:
	 * the rebuilt node would move them to the pin taking its index.
	 */
	UMSL_API void RemoveInput(int32 Index);

	/** Returns the index of the parameter named Name, or INDEX_NONE. Like material parameter names, names aren't case sensitive. */
	UMSL_API int32 FindParameterIndex(FName Name) const;

	/**
	 * Returns Parameter as the expression holds it, replacing the parameter at ReplacedIndex if any: identified like the
	 * one it replaces, by a new id otherwise; the default mesh paint texture only if it is a Texture2D; and for a texture,
	 * with the sampler type of its texture when its own doesn't suit it, like a texture parameter expression given a
	 * texture.
	 */
	UMSL_API FMaterialExpressionUMSLParameter CompleteParameter(const FMaterialExpressionUMSLParameter& Parameter, int32 ReplacedIndex = INDEX_NONE) const;

	/**
	 * Returns why Parameter can't be a parameter of the expression, or an empty string. Its name must be an identifier
	 * the code can read, reserved by neither the language nor an input, and not used by another parameter but the one
	 * at ReplacedIndex, which Parameter replaces, nor by a material cache tag. Its default texture, if any, must be of its type.
	 */
	UMSL_API FString ValidateParameter(const FMaterialExpressionUMSLParameter& Parameter, int32 ReplacedIndex = INDEX_NONE) const;

	/**
	 * Returns why Tag can't be a material cache tag of the expression, or an empty string. Its name must be an identifier
	 * reserved by neither the language, an input nor a parameter, and used by no other tag but the one at ReplacedIndex,
	 * which Tag replaces.
	 */
	UMSL_API FString ValidateMaterialCacheTag(const FMaterialExpressionUMSLMaterialCacheTag& Tag, int32 ReplacedIndex = INDEX_NONE) const;

	/** Returns the index of the material cache tag named Name, or INDEX_NONE. Like parameter names, names aren't case sensitive. */
	UMSL_API int32 FindMaterialCacheTagIndex(FName Name) const;

	/** Reorders Parameters so those of each group are contiguous, at the position of the group's first parameter, keeping their relative order. */
	UMSL_API void SortParametersByGroup();

	/**
	 * GUID of Parameter, playing the role of a parameter expression GUID: kept when it is renamed, and distinct between
	 * copies of the expression.
	 */
	UMSL_API FGuid GetParameterGuid(const FMaterialExpressionUMSLParameter& Parameter) const;


	/** Aggregates the code can use as types, named with an F prefix, e.g. FMaterialAttributes (see FUMSLCompiler::DeclareAggregate). */
	static UMSL_API TArray<const UMaterialAggregate*> GetCodeAggregates();

	/**
	 * What the code of the expression reads by name, with what only the expression knows of it, for code completion:
	 * the inputs, parameters and material cache tags, the parameters of the parameter collections, the channel names,
	 * the enums of enumeration parameters and what the samples of the tags return (see FUMSLCompiler::GetCompletions).
	 */
	UMSL_API struct FUMSLCompletionHost GetCompletionHost() const;
#endif // WITH_EDITOR

	//~ Begin UMaterialExpression Interface
#if WITH_EDITOR
	virtual void GetInnerParameters(TArray<TPair<FName, FMaterialParameterMetadata>>& OutParameters) const override;
	virtual bool GetInnerParameter(const FGuid& Guid, FName* OutName, FMaterialParameterMetadata* OutMeta) const override;
	virtual bool SetParameterValue(const FName& Name, const FMaterialParameterMetadata& Meta, EMaterialExpressionSetParameterValueFlags Flags) override;
	virtual TConstArrayView<TObjectPtr<UMaterialExpression>> GetEquivalentExpressions() const override;
	virtual bool CanReferenceTexture() const override { return true; }
	virtual ReferencedTextureArray GetReferencedTextures() const override;
	virtual void GetTexturesForceMaterialRecompile(TArray<UTexture*>& Textures) const override;
	virtual uint64 GetTexturesForceMaterialRecompileHash() const override;
	virtual void GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex) override;
	virtual void Build(FMaterialEmitter& Em) override;
	virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	virtual FText GetCreationName() const override { return FText::FromString(TEXT("UMSL")); }
	virtual bool MatchesSearchQuery(const TCHAR* SearchQuery) override;
	UE_DEPRECATED_OVERRIDE(5.5, "Use FExpressionInputIterator instead or GetInput() directly.")
	virtual TArrayView<FExpressionInput*> GetInputsView() override;
	virtual FExpressionInput* GetInput(int32 InputIndex) override;
	virtual FName GetInputName(int32 InputIndex) const override;
	virtual EMaterialValueType GetInputValueType(int32 InputIndex) override;
	virtual int32 GetWidth() const override;
	virtual TArray<FExpressionOutput>& GetOutputs() override;
	virtual EMaterialValueType GetOutputValueType(int32 OutputIndex) override;
	virtual bool CanDeletePin(bool bInputPin, int32 PinIndex) const override;
	virtual void DeletePin(bool bInputPin, int32 PinIndex) override;
#endif // WITH_EDITOR
	//~ End UMaterialExpression Interface
	
	//~ Begin UObject Interface.
#if WITH_EDITOR
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
#endif // WITH_EDITOR
	//~ End UObject Interface.

private:
	// The expressions GetEquivalentExpressions returns, and the code and the tags of the material cache tags they were made
	// for, made again when either changed.
	UPROPERTY(Transient, NonTransactional)
	mutable TArray<TObjectPtr<UMaterialExpression>> EquivalentExpressions;
#if WITH_EDITORONLY_DATA
	mutable FString EquivalentExpressionsCode;
	mutable TArray<const UMaterialCacheVirtualTextureTag*> EquivalentExpressionsTags;
#endif // WITH_EDITORONLY_DATA
};
