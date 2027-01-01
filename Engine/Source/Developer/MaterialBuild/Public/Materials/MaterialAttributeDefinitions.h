// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"
#include "Containers/ArrayView.h"
#include "Containers/UnrealString.h"
#include "HAL/CriticalSection.h"
#include "Internationalization/Text.h"
#include "MaterialValueType.h"
#include "Math/Vector4.h"
#include "Misc/Guid.h"
#include "Misc/Optional.h"
#include "Templates/UnrealTemplate.h"

#define UE_API MATERIALBUILD_API

enum EMaterialProperty : int;
enum EShaderFrequency : uint8;

class FMaterialCompiler;
class FShaderKeyGenerator;
class UClass;
class UMaterialExpression;
class UMaterialInterface;
enum EMaterialShadingModel : int;
struct FMaterialShadingModelField;
template <typename T> struct TObjectPtr;

/**
 * Custom attribute blend functions
 */
typedef int32(*MaterialAttributeBlendFunction)(FMaterialCompiler* Compiler, int32 A, int32 B, int32 Alpha);

/**
 * Attribute data describing a material property
 */
class FMaterialAttributeDefinition
{
public:
	FMaterialAttributeDefinition(const FGuid& InGUID, const FString& AttributeName, EMaterialProperty InProperty,
		EMaterialValueType InValueType, const FVector4& InDefaultValue, EShaderFrequency InShaderFrequency,
		int32 InTexCoordIndex = INDEX_NONE, bool bInIsHidden = false, MaterialAttributeBlendFunction InBlendFunction = nullptr);

	bool operator==(const FMaterialAttributeDefinition& Other) const
	{
		return (AttributeID == Other.AttributeID);
	}

	FGuid				AttributeID;
	FVector4			DefaultValue;
	FString				AttributeName;
	EMaterialProperty	Property;
	EMaterialValueType	ValueType;
	EShaderFrequency	ShaderFrequency;
	int32				TexCoordIndex;

	// Optional function pointer for custom blend behavior
	MaterialAttributeBlendFunction BlendFunction;

	// Hidden from auto-generated lists but valid for manual material creation
	bool				bIsHidden;
};

/**
 * Attribute data describing a material property used for a custom output
 */
class FMaterialCustomOutputAttributeDefinition : public FMaterialAttributeDefinition
{
public:
	FMaterialCustomOutputAttributeDefinition(const FGuid& InGUID, UClass* InExpressionClass, const FString& InAttributeName, const FString& InFunctionName, int32 InOutputIndex, bool bInNeedsPreviousFrameEvaluation, EMaterialProperty InProperty,
		EMaterialValueType InValueType, const FVector4& InDefaultValue, EShaderFrequency InShaderFrequency, MaterialAttributeBlendFunction InBlendFunction = nullptr);

	bool operator==(const FMaterialCustomOutputAttributeDefinition& Other) const
	{
		return (AttributeID == Other.AttributeID);
	}

	/** Returns the class of the expressions that write this custom output, or null if its module isn't loaded. */
	UClass* GetExpressionClass() const
	{
		return ExpressionClassFunction ? ExpressionClassFunction() : ExpressionClass;
	}

	FString				FunctionName; // Name of function used to access attribute in shader code
	int32				OutputIndex;
	bool				bNeedsPreviousFrameEvaluation;
	UClass*				ExpressionClass; // Null for custom outputs whose expression class is in this module: read the class with GetExpressionClass

private:
	friend class FMaterialAttributeDefinitions;

	// The StaticClass function of a class in this module. The definitions are created during static initialization, when classes don't exist yet.
	UClass*				(*ExpressionClassFunction)() = nullptr;
};

/**
 * Material property to attribute data mappings. The material compiler and expression parts are in Engine's FMaterialAttributeDefinitionMap.
 */
class FMaterialAttributeDefinitions
{
public:
	UE_API FMaterialAttributeDefinitions();

	/** Returns the display name of a material attribute */
	static UE_API const FString& GetAttributeName(EMaterialProperty Property);

	/** Returns the display name of a material attribute */
	static UE_API const FString& GetAttributeName(const FGuid& AttributeID);

#if WITH_EDITOR
	/** Returns the display name of a material attribute, accounting for overrides based on properties of a given material */
	static UE_API FText GetDisplayNameForMaterial(EMaterialProperty Property, const UMaterialInterface* Material);

	/** Returns the display name of a material attribute, accounting for overrides based on properties of a given material */
	static UE_API FText GetDisplayNameForMaterial(const FGuid& AttributeID, const UMaterialInterface* Material);
#endif

	/** Returns the value type of a material attribute */
	static UE_API EMaterialValueType GetValueType(EMaterialProperty Property);

	/** Returns the value type of a material attribute */
	static UE_API EMaterialValueType GetValueType(const FGuid& AttributeID);

	/** Returns the default value of a material property */
	static UE_API FVector4f GetDefaultValue(EMaterialProperty Property);

	/** Returns the default value of a material attribute */
	static UE_API FVector4f GetDefaultValue(const FGuid& AttributeID);

	/** Returns the shader frequency of a material attribute */
	static UE_API EShaderFrequency GetShaderFrequency(EMaterialProperty Property);

	/** Returns the shader frequency of a material attribute */
	static UE_API EShaderFrequency GetShaderFrequency(const FGuid& AttributeID);

	/** Returns the bit index of this property in the bitmasks returned by GetBitmask(), GetConnectedMaterialAttributesBitmask() */
	static UE_API int32 GetIndex(EMaterialProperty Property);

	/** Returns the bit index of this attribute in the bitmasks returned by GetBitmask(), GetConnectedMaterialAttributesBitmask() and GetCustomOutputNodesBitmask() */
	static UE_API int32 GetIndex(const FGuid& AttributeID);

	/** Returns a bitmask with just the bit corresponding to this property set */
	static UE_API uint64 GetBitmask(EMaterialProperty Property);

	/** Returns a bitmask with just the bit corresponding to this attribute set */
	static UE_API uint64 GetBitmask(const FGuid& AttributeID);

	/** Checks if the bit corresponding to the property/attribute is set in the bitmask */
	static UE_API bool IsAttributeInBitmask(uint64 Bitmask, EMaterialProperty Property);

	/** Checks if the bit corresponding to the property/attribute is set in the bitmask */
	static UE_API bool IsAttributeInBitmask(uint64 Bitmask, const FGuid& AttributeID);

#if WITH_EDITOR
	/** Returns a bitmask of all attributes/properties that are set via Set/MakeMaterialAttribute expressions, taking material function calls into account */
	static UE_API uint64 GetConnectedMaterialAttributesBitmask(TConstArrayView<TObjectPtr<UMaterialExpression>> Expressions);

	/** Returns a bitmask of all attributes/properties that are set via Set/MakeMaterialAttribute expressions, taking material function calls into account */
	static UE_API uint64 GetConnectedMaterialAttributesBitmask(TConstArrayView<UMaterialExpression*> Expressions);
#endif

	/** Returns the attribute ID for a matching material property */
	static UE_API FGuid GetID(EMaterialProperty Property);

	/** Returns a the material property matching the specified attribute AttributeID */
	static UE_API EMaterialProperty GetProperty(const FGuid& AttributeID);

	/** Returns the custom blend function of a material attribute */
	static UE_API MaterialAttributeBlendFunction GetBlendFunction(const FGuid& AttributeID);

	/** Returns a default attribute AttributeID */
	static UE_API FGuid GetDefaultID();

	/** Appends a hash of the property map intended for use with the DDC key */
	static UE_API void AppendDDCKeyString(FUtf8StringBuilderBase& String);
	static UE_API void AppendDDCKey(FShaderKeyGenerator& KeyGen);

	/** Appends a new attribute definition to the custom output list */
	static UE_API void AddCustomAttribute(const FGuid& AttributeID, UClass* ExpressionClass,
		const FString& AttributeName, const FString& FunctionName, int32 OutputIndex, EMaterialValueType ValueType,
		const FVector4& DefaultValue, EShaderFrequency ShaderFrequency, bool bNeedsPreviousFrameEvaluation = false,
		MaterialAttributeBlendFunction BlendFunction = nullptr);

#if WITH_EDITOR
	/** Called once the custom outputs are baked into other tables; adding a custom output after this is an error. */
	static UE_API void FreezeCustomAttributes();
#endif

	/** Returns the first custom attribute ID that has the specificed attribute name */
	static UE_API FGuid GetCustomAttributeID(const FString& AttributeName);

	/**
	 * Returns the first custom attribute definition that has the specificed attribute name.
	 * This function is not threadsafe, do not use. Use GetCustomAttributeCopy instead.
	 * TODO: Deprecate this function.
	 */
	static UE_API const FMaterialCustomOutputAttributeDefinition* GetCustomAttribute(const FString& AttributeName);
	/** Returns the first custom attribute definition that has the specificed attribute name. */
	static UE_API TOptional<FMaterialCustomOutputAttributeDefinition> GetCustomAttributeCopy(const FString& AttributeName);

	/**
	 * Returns the first custom attribute definition that has the specificed attribute AttributeID.
	 * This function is not threadsafe, do not use. Use GetCustomAttributeCopy instead.
	 * TODO: Deprecate this function.
	 */
	static UE_API const FMaterialCustomOutputAttributeDefinition* GetCustomAttribute(const FGuid& AttributeID);
	/** Returns the first custom attribute definition that has the specificed attribute AttributeID. */
	static UE_API TOptional<FMaterialCustomOutputAttributeDefinition> GetCustomAttributeCopy(const FGuid& AttributeID);

	/** Returns a list of registered custom attributes */
	static UE_API void GetCustomAttributeList(TArray<FMaterialCustomOutputAttributeDefinition>& CustomAttributeList);

	/**
	 * This function is not threadsafe, do not use. Use GetReadLockedOrderedVisibleAttributeList instead.
	 * TODO: Deprecate this function.
	 */
	static UE_API const TArray<FGuid>& GetOrderedVisibleAttributeList();

	struct FReadLockedOrderVisibleAttributeList : public FNoncopyable
	{
	public:
		UE_API ~FReadLockedOrderVisibleAttributeList();
		const TArray<FGuid>& List;
	private:
		FReadLockedOrderVisibleAttributeList();
		FReadLockedOrderVisibleAttributeList(FReadLockedOrderVisibleAttributeList&&) = delete;
		FReadLockedOrderVisibleAttributeList& operator=(FReadLockedOrderVisibleAttributeList&&) = delete;
		friend FMaterialAttributeDefinitions;
	};
	static UE_API FReadLockedOrderVisibleAttributeList GetReadLockedOrderedVisibleAttributeList();

	/** Returns a list of display names and their associated GUIDs for material properties */
	static UE_API void GetAttributeNameToIDList(TArray<TPair<FString, FGuid>>& NameToIDList);

private:
	// Engine's material compiler and expression parts of the map, until those move below Engine.
	friend class FMaterialAttributeDefinitionMap;

	// Functions that we call internally from other functions on the class, the caller guarantees that the readlock
	// is already held.
	static int32 GetIndexInLock(EMaterialProperty Property);
	static int32 GetIndexInLock(const FGuid& AttributeID);
	static uint64 GetBitmaskInLock(EMaterialProperty Property);
	static UE_API uint64 GetBitmaskInLock(const FGuid& AttributeID);

#if WITH_EDITOR
	template<typename ExpressionsArrayType>
	static uint64 GetConnectedMaterialAttributesBitmask_Internal(const ExpressionsArrayType& Expressions);

	// Helper functions to determine display name based on shader model, material domain, etc.
	static FText GetAttributeOverrideForMaterialInLock(const FGuid& AttributeID, const UMaterialInterface* Material);
	static FString GetPinNameFromShadingModelFieldInLock(FMaterialShadingModelField InShadingModels,
		const TArray<TKeyValuePair<EMaterialShadingModel, FString>>& InCustomShadingModelPinNames,
		const FString& InDefaultPinName);
#endif

	// Internal map management
	void InitializeAttributeMap();

	void Add(const FGuid& AttributeID, const FString& AttributeName, EMaterialProperty Property,
		EMaterialValueType ValueType, const FVector4& DefaultValue, EShaderFrequency ShaderFrequency,
		int32 TexCoordIndex = INDEX_NONE, bool bIsHidden = false, MaterialAttributeBlendFunction BlendFunction = nullptr);
	void AddCustomAttributeInner(const FGuid& AttributeID, UClass* ExpressionClass, const FString& AttributeName,
		const FString& FunctionName, int32 OutputIndex, EMaterialValueType ValueType, const FVector4& DefaultValue,
		EShaderFrequency ShaderFrequency, bool bNeedsPreviousFrameEvaluation = false,
		MaterialAttributeBlendFunction BlendFunction = nullptr);


	UE_API FMaterialAttributeDefinition* Find(const FGuid& AttributeID);
	UE_API FMaterialAttributeDefinition* Find(EMaterialProperty Property);

	static UE_API FMaterialAttributeDefinitions GMaterialPropertyAttributesMap;

	TMap<EMaterialProperty, FMaterialAttributeDefinition>	AttributeMap; // Fixed map of compile-time definitions
	TArray<FMaterialCustomOutputAttributeDefinition>		CustomAttributes; // Array of custom output definitions
	TArray<FGuid>											OrderedVisibleAttributeList; // List used for consistency with e.g. combobox filling

	FString													AttributeDDCString;
	bool bIsInitialized;
#if WITH_EDITOR
	bool bCustomAttributesFrozen = false;
#endif
};

namespace UE::MaterialAttributeDefinitionMap
{
	/** Guards the definitions */
	extern UE_API FRWLock GlobalDDCStringLock;
}

#undef UE_API
