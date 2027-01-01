// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// This file is also compiled into programs that do not link Engine. It may include only Core,
// CoreUObject and the EdGraph directory of EngineCore.

#pragma once

#include "CoreMinimal.h"
#include "EdGraph/EdGraphPinDirection.h"
#include "Misc/Guid.h"
#include "Templates/Casts.h"
#include "UObject/Class.h"
#include "UObject/ObjectMacros.h"
#include "UObject/ObjectPtr.h"
#include "UObject/WeakObjectPtr.h"
#include "EdGraphPinType.generated.h"

struct FEdGraphPinType;

inline const TCHAR* const LexToString(const EEdGraphPinDirection State)
{
	switch (State)
	{
	case EEdGraphPinDirection::EGPD_Input:
		return TEXT("Input");
	case EEdGraphPinDirection::EGPD_Output:
		return TEXT("Output");
	case EEdGraphPinDirection::EGPD_MAX:
	default:
		break;
	}

	checkf(false, TEXT("Missing EEdGraphPinDirection Type: %d"), static_cast<const int32>(State));
	return TEXT("");
}

/**
  * Struct used to define information for terminal types, e.g. types that can be contained
  * by a container. Currently can represent strong/weak references to a type (only UObjects), 
  * a structure, or a primitive. Support for "Container of Containers" is done by wrapping 
  * a structure, rather than implicitly defining names for containers.
  */
USTRUCT()
struct FEdGraphTerminalType
{
	GENERATED_USTRUCT_BODY()

	FEdGraphTerminalType()
		: TerminalCategory()
		, TerminalSubCategory()
		, TerminalSubCategoryObject(nullptr)
		, bTerminalIsConst(false)
		, bTerminalIsWeakPointer(false)
		, bTerminalIsUObjectWrapper(false)
	{
	}

	/** Category */
	UPROPERTY()
	FName TerminalCategory;

	/** Sub-category */
	UPROPERTY()
	FName TerminalSubCategory;

	/** Sub-category object */
	UPROPERTY()
	TWeakObjectPtr<UObject> TerminalSubCategoryObject;

	/** Whether or not this pin is a immutable const value */
	UPROPERTY()
	bool bTerminalIsConst;

	/** Whether or not this is a weak reference */
	UPROPERTY()
	bool bTerminalIsWeakPointer;

	/** Whether or not this is a "wrapped" Unreal object ptr type (e.g. TSubclassOf<T> instead of UClass*) */
	UPROPERTY()
	bool bTerminalIsUObjectWrapper;

	/** Creates a TerminalType from the primary portion of the PinType */
	static ENGINE_API FEdGraphTerminalType FromPinType(const FEdGraphPinType& PinType);

	friend FArchive& operator<<(FArchive& Ar, FEdGraphTerminalType& P);

	friend inline bool operator!= (const FEdGraphTerminalType& A, const FEdGraphTerminalType& B)
	{
		return A.TerminalCategory != B.TerminalCategory
			|| A.TerminalSubCategory != B.TerminalSubCategory
			|| A.TerminalSubCategoryObject != B.TerminalSubCategoryObject
			|| A.bTerminalIsConst != B.bTerminalIsConst
			|| A.bTerminalIsWeakPointer != B.bTerminalIsWeakPointer;
	}

	friend inline bool operator==(const FEdGraphTerminalType& A, const FEdGraphTerminalType& B)
	{
		return !(A != B);
	}
};

/** Enum used to define what container type a pin represents. */
UENUM()
enum class EPinContainerType : uint8
{
	None,
	Array,
	Set,
	Map
};

USTRUCT()
struct FSimpleMemberReference
{
	GENERATED_USTRUCT_BODY()

	/** 
	 * Most often the Class that this member is defined in. Could be a UPackage 
	 * if it is a native delegate signature function (declared globally).
	 */
	UPROPERTY()
	TObjectPtr<UObject> MemberParent;

	/** Name of the member */
	UPROPERTY()
	FName MemberName;

	/** The Guid of the member */
	UPROPERTY()
	FGuid MemberGuid;

	FSimpleMemberReference() : MemberParent(nullptr) {}

	void Reset()
	{
		operator=(FSimpleMemberReference());
	}

	bool operator==(const FSimpleMemberReference& Other) const
	{
		return (MemberParent == Other.MemberParent)
			&& (MemberName == Other.MemberName)
			&& (MemberGuid == Other.MemberGuid);
	}

	/* For backwards compatibility (when MemberParent used to exclusively be a class) */
	UClass* GetMemberParentClass() const
	{
		return Cast<UClass>(MemberParent);
	}
};

inline FArchive& operator<<(FArchive& Ar, FSimpleMemberReference& Data)
{
	Ar << Data.MemberParent;
	Ar << Data.MemberName;
	Ar << Data.MemberGuid;
	return Ar;
}

/** Struct used to define the type of information carried on this pin */
USTRUCT(BlueprintType)
struct FEdGraphPinType
{
	GENERATED_USTRUCT_BODY()

	/** Category of pin type */
	UPROPERTY()
	FName PinCategory;

	/** Sub-category of pin type */
	UPROPERTY()
	FName PinSubCategory;

	/** Sub-category object */
	UPROPERTY()
	TWeakObjectPtr<UObject> PinSubCategoryObject;

	/** Sub-category member reference */
	UPROPERTY()
	FSimpleMemberReference PinSubCategoryMemberReference;

	/** Data used to determine value types when bIsMap is true */
	UPROPERTY()
	FEdGraphTerminalType PinValueType;

	UPROPERTY()
	EPinContainerType ContainerType;

private:
	/** UE_DEPRECATED(4.17) Whether or not this pin represents an array of values */
	UPROPERTY()
	uint8 bIsArray_DEPRECATED:1;

public:
	/** Whether or not this pin is a value passed by reference or not */
	UPROPERTY()
	uint8 bIsReference:1;

	/** Whether or not this pin is a immutable const value */
	UPROPERTY()
	uint8 bIsConst:1;

	/** Whether or not this is a weak reference */
	UPROPERTY()
	uint8 bIsWeakPointer:1;

	/** Whether or not this is a "wrapped" Unreal object ptr type (e.g. TSubclassOf<T> instead of UClass*) */
	UPROPERTY()
	uint8 bIsUObjectWrapper:1;

	/** Set to true if the type was serialized prior to BlueprintPinsUseRealNumbers */
	UPROPERTY()
	uint8 bSerializeAsSinglePrecisionFloat:1;

	inline bool IsContainer() const { return (ContainerType != EPinContainerType::None); }
	inline bool IsArray() const { return (ContainerType == EPinContainerType::Array); }
	inline bool IsSet() const { return (ContainerType == EPinContainerType::Set); }
	inline bool IsMap() const { return (ContainerType == EPinContainerType::Map); }

public:
	FEdGraphPinType() 
		: PinSubCategoryObject(nullptr)
		, ContainerType(EPinContainerType::None)
		, bIsArray_DEPRECATED(false)
		, bIsReference(false)
		, bIsConst(false)
		, bIsWeakPointer(false)
		, bIsUObjectWrapper(false)
		, bSerializeAsSinglePrecisionFloat(false)
	{
	}

	FEdGraphPinType(FName InPinCategory, FName InPinSubCategory, UObject* InPinSubCategoryObject, EPinContainerType InPinContainerType, bool bInIsReference, const FEdGraphTerminalType& InValueTerminalType )
		: PinCategory(InPinCategory)
		, PinSubCategory(InPinSubCategory)
		, PinSubCategoryObject(InPinSubCategoryObject)
		, PinValueType(InValueTerminalType)
		, ContainerType(InPinContainerType)
		, bIsArray_DEPRECATED(false)
		, bIsReference(bInIsReference)
		, bIsConst(false)
		, bIsWeakPointer(false)
		, bIsUObjectWrapper(false)
		, bSerializeAsSinglePrecisionFloat(false)
	{
	}

	bool operator == ( const FEdGraphPinType& Other ) const
	{
		return (PinCategory == Other.PinCategory)
			&& (PinSubCategory == Other.PinSubCategory)
			&& (PinSubCategoryObject == Other.PinSubCategoryObject)
			&& (PinValueType == Other.PinValueType)
			&& (ContainerType == Other.ContainerType)
			&& (bIsReference == Other.bIsReference)
			&& (bIsWeakPointer == Other.bIsWeakPointer)
			&& (PinSubCategoryMemberReference == Other.PinSubCategoryMemberReference)
			&& (bIsConst == Other.bIsConst);
	}
	bool operator != ( const FEdGraphPinType& Other ) const
	{
		return !(*this == Other);
	}

	void ResetToDefaults()
	{
		PinCategory = NAME_None;
		PinSubCategory = NAME_None;
		PinSubCategoryObject = nullptr;
		PinValueType = FEdGraphTerminalType();
		PinSubCategoryMemberReference.Reset();
		ContainerType = EPinContainerType::None;
		bIsReference = false;
		bIsWeakPointer = false;
		bIsUObjectWrapper = false;
		bSerializeAsSinglePrecisionFloat = false;
		bIsConst = false;
	}

	ENGINE_API bool Serialize(FArchive& Ar);
	ENGINE_API void PostSerialize(const FArchive& Ar);
#if WITH_EDITORONLY_DATA
	ENGINE_API static void DeclareCustomVersions(FArchive& Ar);
#endif

	static ENGINE_API FEdGraphPinType GetPinTypeForTerminalType( const FEdGraphTerminalType& TerminalType );
	static ENGINE_API FEdGraphPinType GetTerminalTypeForContainer( const FEdGraphPinType& ContainerType );

	static EPinContainerType ToPinContainerType(const bool bInIsArray, const bool bInIsSet, const bool bInIsMap)
	{
		EPinContainerType ContainerType = EPinContainerType::None;

		if (bInIsArray)
		{
			check(!bInIsSet && !bInIsMap);
			ContainerType = EPinContainerType::Array;
		}
		else if (bInIsSet)
		{
			check(!bInIsMap);
			ContainerType = EPinContainerType::Set;
		}
		else if (bInIsMap)
		{
			ContainerType = EPinContainerType::Map;
		}

		return ContainerType;
	}

};

template<>
struct TStructOpsTypeTraits< FEdGraphPinType > : public TStructOpsTypeTraitsBase2< FEdGraphPinType >
{
	enum 
	{
		WithSerializer = true,
		WithNessCompatibleSerializer = true,
		WithPostSerialize = true
	};
	static constexpr EPropertyObjectReferenceType WithSerializerObjectReferences = EPropertyObjectReferenceType::Weak;
};
