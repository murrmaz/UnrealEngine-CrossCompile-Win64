// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "UPartialTestClasses.h"
#include "Net/Core/PushModel/PushModelPartials.h"
#include "UObject/AssetRegistryTagsContext.h"
#include "UObject/ObjectSaveContext.h"
#include "UPartialTestPartials.generated.h"

UPARTIAL(UTestPartialObject)
struct FTestObjectPartial
{
	GENERATED_BODY()

	UPROPERTY()
	int32 PartialValue = 43;

	UPROPERTY()
	FString PartialString = TEXT("PartialDefault");

	UPROPERTY()
	TArray<int32> PartialArray;

	FTestObjectPartial()
	{
		PartialArray.Add(1);
		PartialArray.Add(2);
		PartialArray.Add(3);
	}

	void BeginDestroy()
	{
		PartialArray.Empty();
	}
};

UPARTIAL(UTestPartialObject)
struct FSecondObjectPartial
{
	GENERATED_BODY()

	UPROPERTY()
	float PartialFloat = 3.14f;

	UPROPERTY()
	bool bPartialBool = true;
};

UPARTIAL(UDerivedTestPartialObject)
struct FDerivedObjectPartial
{
	GENERATED_BODY()

	UPROPERTY()
	int32 DerivedPartialValue = 999;

	UPROPERTY(EditDefaultsOnly, Category = "VALUE")
	TSubclassOf<UObject> ComponentClass;

	UPROPERTY(EditDefaultsOnly, Category = "VALUE")
	TSoftObjectPtr<UObject> SomeTexture;
};

// Its owner gets the Partial flag from the base class
UPARTIAL(UDerivedDerivedTestPartialObject)
struct FDerivedDerivedObjectPartial
{
	GENERATED_BODY()

	UPROPERTY()
	int32 DerivedDerivedPartialValue = 777;
};

UENUM()
enum class ETestPartialEnum : uint8
{
	ValueA,
	ValueB,
	ValueC
};

UPARTIAL(UTestPartialObject)
struct FAdvancedContainerPartial
{
	GENERATED_BODY()

	UPROPERTY()
	TMap<int32, FString> PartialMap;

	UPROPERTY()
	TSet<int32> PartialSet;

	UPROPERTY()
	ETestPartialEnum PartialEnum = ETestPartialEnum::ValueA;

	FAdvancedContainerPartial()
	{
		PartialMap.Add(1, TEXT("One"));
		PartialMap.Add(2, TEXT("Two"));

		PartialSet.Add(10);
		PartialSet.Add(20);
		PartialSet.Add(30);
	}
};

DECLARE_DYNAMIC_DELEGATE_OneParam(FTestPartialDelegate, int32, Value);
DECLARE_DYNAMIC_MULTICAST_DELEGATE_OneParam(FTestPartialMulticastDelegate, int32, Value);

UPARTIAL(UTestPartialObject)
struct FAdvancedTypesPartial
{
	GENERATED_BODY()

	UPROPERTY()
	TObjectPtr<UClass> PartialClass = nullptr;

	UPROPERTY()
	uint16 PartialUInt16 = 12345;

	UPROPERTY()
	uint64 PartialUInt64 = 9876543210;

	UPROPERTY()
	FTestPartialDelegate PartialDelegate;

	UPROPERTY()
	FTestPartialMulticastDelegate PartialMulticastDelegate;
};

UPARTIAL(UTestPartialObject)
struct FTestFunctionPartial
{
	GENERATED_BODY()

	UPROPERTY()
	int32 FunctionCallCount = 0;

	UFUNCTION()
	void IncrementCounter()
	{
		FunctionCallCount++;
	}

	UFUNCTION()
	int32 GetCounter() const
	{
		return FunctionCallCount;
	}

	UFUNCTION()
	int32 AddNumbers(int32 A, int32 B)
	{
		return A + B;
	}

	UFUNCTION()
	void SetOwnerValue(int32 NewValue)
	{
		GetOwner().NativeValue = NewValue;
	}
};

UPARTIAL(UTestPartialObject)
struct FTestOutlinedFunctionPartial
{
	GENERATED_BODY()

	UPROPERTY()
	int32 StoredValue = 42;

	UFUNCTION()
	FOUNDATIONTESTS_API int32 GetStoredValue() const;

	UFUNCTION()
	FOUNDATIONTESTS_API void SetStoredValue(int32 NewValue);

	UFUNCTION()
	FOUNDATIONTESTS_API int32 MultiplyStoredValue(int32 Multiplier);

	UFUNCTION()
	FOUNDATIONTESTS_API int32 GetOwnerNativeValue() const;
};

UPARTIAL(UTestPartialObject)
struct FTestEmptyPartial
{
	GENERATED_BODY()
};

// Native accessors are members of the partial. Reflected reads and writes on the owner object go through them
UPARTIAL(UTestPartialObject)
struct FTestAccessorPartial
{
	GENERATED_BODY()

	int32 GetRawValue() const { return AccessorValue; }
	UObject* GetRawObject() const { return AccessorObject; }

	int32 SetterCalls = 0;
	mutable int32 GetterCalls = 0;

private:
	UPROPERTY(Setter = SetAccessorValue, Getter = GetAccessorValue)
	int32 AccessorValue = 5;

	UPROPERTY(Setter, Getter)
	TObjectPtr<UObject> AccessorObject;

	UPROPERTY()
	int32 PlainValue = 6;

	UPROPERTY(Getter = GetDesc)
	FString Desc = "Partial";

	// Named like a virtual function of UObject, which is fine for an accessor since the wrapper of the property calls it
	FString GetDesc() const
	{
		++GetterCalls;
		return Desc;
	}

	void SetAccessorValue(int32 InValue)
	{
		++SetterCalls;
		AccessorValue = InValue;
		GetOwner().NativeValue = InValue;
	}

	int32 GetAccessorValue() const
	{
		++GetterCalls;
		return AccessorValue;
	}

	void SetAccessorObject(UObject* InObject)
	{
		++SetterCalls;
		AccessorObject = InObject;
	}

	UObject* GetAccessorObject() const
	{
		++GetterCalls;
		return AccessorObject;
	}
};

// Non-public reflected members: the generated statics must be able to take their offsets,
// and the generated lifetime wrappers must reach a non-public constructor and BeginDestroy
UPARTIAL(UTestPartialObject)
struct FTestAccessPartial
{
	GENERATED_BODY()

	int32 GetProtectedValue() const { return ProtectedValue; }
	int32 GetPrivateValue() const { return PrivateValue; }
	const FString& GetPrivateString() const { return PrivateString; }
	bool GetPrivateBitfield() const { return bPrivateBitfield; }

	// Counted across all instances, since GC frees the partial before the test can look at it
	static int32 GetBeginDestroyCount() { return BeginDestroyCount; }
	static int32 GetDestructCount() { return DestructCount; }

	UFUNCTION(BlueprintPure, Category = "PartialTest")
	int32 GetPrivateValueBP() const { return PrivateValue; }

protected:
	UPROPERTY(EditDefaultsOnly, Category = "PartialTest")
	int32 ProtectedValue = 7;

	UPROPERTY()
	TArray<int32> ProtectedArray;

	UFUNCTION()
	int32 AddToProtectedValue(int32 Value) const { return ProtectedValue + Value; }

private:
	FTestAccessPartial()
		: bPrivateBitfield(true)
	{
		ProtectedArray = { 1, 2 };
	}

	~FTestAccessPartial()
	{
		++DestructCount;
	}

	void BeginDestroy()
	{
		++BeginDestroyCount;
	}

	UPROPERTY()
	int32 PrivateValue = 11;

	UPROPERTY()
	FString PrivateString = TEXT("Private");

	UPROPERTY()
	uint8 bPrivateBitfield : 1;

	UFUNCTION()
	void SetPrivateValue(int32 NewValue) { PrivateValue = NewValue; }

	static inline int32 BeginDestroyCount = 0;
	static inline int32 DestructCount = 0;
};

UPARTIAL(UBlueprintablePartialObject)
struct FBlueprintFunctionPartial
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadWrite, Category = "PartialTest")
	int32 Counter = 0;

	UFUNCTION(BlueprintCallable, Category = "PartialTest")
	void IncrementBPCounter()
	{
		Counter++;
	}

	UFUNCTION(BlueprintPure, Category = "PartialTest")
	int32 GetBPCounter() const
	{
		return Counter;
	}

	UFUNCTION(BlueprintCallable, Category = "PartialTest")
	int32 MultiplyBP(int32 A, int32 B)
	{
		return A * B;
	}

	UFUNCTION(BlueprintCallable, Category = "PartialTest")
	void SetOwnerBlueprintValue(int32 NewValue)
	{
		GetOwner().BlueprintValue = NewValue;
	}

	UFUNCTION(BlueprintPure, Category = "PartialTest")
	int32 GetOwnerBlueprintValue() const
	{
		return GetOwner().BlueprintValue;
	}

	// UHT makes const BlueprintCallable functions with outputs BlueprintPure, as it does for functions of classes
	UFUNCTION(BlueprintCallable, Category = "PartialTest")
	int32 GetBPCounterAutoPure() const
	{
		return Counter;
	}

	UFUNCTION(BlueprintCallable, BlueprintPure = false, Category = "PartialTest")
	int32 GetBPCounterForcedImpure() const
	{
		return Counter;
	}
};


UPARTIAL(USerializationTestObject)
struct FSerializationTestPartial
{
	GENERATED_BODY()

	UPROPERTY()
	int32 PartialInt = 42;

	UPROPERTY()
	FString PartialString = TEXT("Partial");

	UPROPERTY()
	TArray<int32> PartialArray;

	UPROPERTY()
	TOptional<int32> PartialOptional;

	UPROPERTY()
	int32 PartialStaticArray[3];

	FSerializationTestPartial()
	{
		PartialArray = {1, 2, 3};
		PartialOptional = 999;
		PartialStaticArray[0] = 10;
		PartialStaticArray[1] = 20;
		PartialStaticArray[2] = 30;
	}
};

UPARTIAL(UDerivedSerializationTestObject)
struct FDerivedSerializationTestPartial
{
	GENERATED_BODY()

	UPROPERTY()
	float DerivedPartialFloat = 3.14f;
};

// Properties moved out of UMovedPropertyNativeObject's layout, kept protected as they would be on the original class
UPARTIAL(UMovedPropertyPartialObject)
struct FMovedPropertyPartial
{
	GENERATED_BODY()

	int32 GetMovedValue() const { return MovedValue; }
	const FString& GetMovedString() const { return MovedString; }

protected:
	UPROPERTY()
	int32 MovedValue = 2;

	UPROPERTY()
	FString MovedString = TEXT("Default");
};

// Implements the interfaces on behalf of UPartialInterfaceOwnerObject
UPARTIAL(UPartialInterfaceOwnerObject)
struct FTestInterfacePartial final : public ITestPartialCallableInterface, public ITestPartialEventInterface
{
	GENERATED_BODY()

	UPROPERTY()
	int32 InterfaceValue = 11;

	virtual int32 GetPlainValue() const override { return InterfaceValue; }
	virtual int32 GetCallableValue() const override { return InterfaceValue + 1; }
	virtual int32 GetNativeEventValue_Implementation() const override { return InterfaceValue + 2; }
};

// No reflected members, only native ones that still need memory of their own
UPARTIAL(UNativeOnlyPartialObject)
struct FNativeOnlyPartial
{
	GENERATED_BODY()

	int64 NativeA = 0x1111;
	int64 NativeB = 0x2222;
};

UPARTIAL(UAlignmentBasePartialObject)
struct FAlignmentBasePartial
{
	GENERATED_BODY()

	UPROPERTY()
	int32 BaseValue = 0x1234;
};

// Aligned to more than its owner class, so the partial memory in front of the base class's partials needs padding
UPARTIAL(UAlignmentDerivedPartialObject)
struct FOverAlignedPartial
{
	GENERATED_BODY()

	alignas(16) uint8 Data[16] = {};
};

UPARTIAL(UAlignmentMoreDerivedPartialObject)
struct FAlignmentMoreDerivedPartial
{
	GENERATED_BODY()

	UPROPERTY()
	int32 MoreDerivedValue = 0x5678;
};

// Implements the interfaces on behalf of UOverridablePartialObject, with virtuals that partials of subclasses override
UPARTIAL(UOverridablePartialObject)
struct FOverridablePartial : public ITestPartialCallableInterface, public ITestPartialEventInterface
{
	GENERATED_BODY()

	UPROPERTY()
	int32 PartialValue = 10;

	virtual ~FOverridablePartial() = default;

	// Identifies the partial type constructed in the object
	virtual int32 GetKind() const { return 1; }

	virtual int32 GetPlainValue() const override { return PartialValue; }
	virtual int32 GetCallableValue() const override { return GetPlainValue() + 1; }
	virtual int32 GetNativeEventValue_Implementation() const override { return GetPlainValue() + 2; }

	UFUNCTION()
	int32 GetKindUFunction() const { return GetKind(); }

	// The thunk calls through the partial in the object, so ProcessEvent dispatches to the native override in an overriding partial
	UFUNCTION()
	virtual int32 GetVirtualUFunctionValue() const { return 100; }

	// Counted across all instances, since GC frees the partial before the test can look at it
	static inline int32 BeginDestroyCount = 0;

protected:
	void BeginDestroy()
	{
		++BeginDestroyCount;
	}
};

// Constructed in place of FOverridablePartial in UOverridingPartialObject and its subclasses
UPARTIAL(UOverridingPartialObject)
struct FOverridingPartial : public FOverridablePartial
{
	GENERATED_BODY()

	~FOverridingPartial()
	{
		++DestructCount;
	}

	virtual int32 GetKind() const override { return 2; }

	virtual int32 GetVirtualUFunctionValue() const override { return 200; }

	// GetOwner() returns the subclass, so the override reaches the subclass's state
	virtual int32 GetPlainValue() const override { return PartialValue + GetOwner().DerivedOwnerValue; }

	UFUNCTION()
	int32 GetOverridingValue() const { return GetPlainValue() * 2; }

	static inline int32 DestructCount = 0;
};

// Regular partial next to the override, which must get memory of its own
UPARTIAL(UOverridingPartialObject)
struct FOverridingObjectExtraPartial
{
	GENERATED_BODY()

	UPROPERTY()
	int32 ExtraValue = 55;
};

// Second level override, constructed in place of FOverridablePartial in UMoreDerivedOverridingPartialObject
UPARTIAL(UMoreDerivedOverridingPartialObject)
struct FMoreDerivedOverridingPartial final : public FOverridingPartial
{
	GENERATED_BODY()

	virtual int32 GetKind() const override { return 3; }

	static inline int32 MoreDerivedBeginDestroyCount = 0;

protected:
	void BeginDestroy()
	{
		FOverridingPartial::BeginDestroy();
		++MoreDerivedBeginDestroyCount;
	}
};

// Its BeginDestroy is private, so only the wrapper generated into this partial can call it
UPARTIAL(UOverridablePartialObject)
struct FPrivateBeginDestroyPartial
{
	GENERATED_BODY()

	virtual int32 GetKind() const { return 1; }

	// Counted across all instances, since GC frees the partial before the test can look at it
	static inline int32 BeginDestroyCount = 0;

private:
	void BeginDestroy()
	{
		++BeginDestroyCount;
	}
};

// Inherits the private BeginDestroy, which its own generated code can't call
UPARTIAL(UOverridingPartialObject)
struct FPrivateBeginDestroyOverridingPartial : public FPrivateBeginDestroyPartial
{
	GENERATED_BODY()

	virtual int32 GetKind() const override { return 2; }
};

// Reaches protected and private members of its owner, which befriends it
UPARTIAL(UPartialFriendOwnerObject)
struct FFriendPartial
{
	GENERATED_BODY()

	virtual ~FFriendPartial() = default;

	virtual int32 ReadOwner() const { return GetOwner().ProtectedOwnerValue + GetOwner().PrivateOwnerValue; }

	UFUNCTION()
	int32 GetOwnerSumUFunction() const { return GetOwner().GetOwnerSum(); }

	UFUNCTION()
	void SetOwnerPrivateValue(int32 NewValue) { GetOwner().SetPrivateOwnerValue(NewValue); }
};

// Reaches private members of the subclass, which befriends the override
UPARTIAL(UPartialFriendDerivedOwnerObject)
struct FFriendOverridePartial : public FFriendPartial
{
	GENERATED_BODY()

	virtual int32 ReadOwner() const override { return FFriendPartial::ReadOwner() + GetOwner().DerivedPrivateValue; }
};

// Bitfields spanning more than one byte, with a native bool and plain values around them to catch writes to the wrong place
UPARTIAL(UBitfieldPartialObject)
struct FBitfieldPartial
{
	GENERATED_BODY()

	FBitfieldPartial()
		: bBit0(true), bBit1(false), bBit2(true), bBit3(false), bBit4(true)
		, bBit5(false), bBit6(true), bBit7(false), bBit8(true), bBit9(false)
	{
	}

	UPROPERTY()
	int32 ValueBefore = 31;

	UPROPERTY()
	uint8 bBit0 : 1;
	UPROPERTY()
	uint8 bBit1 : 1;
	UPROPERTY()
	uint8 bBit2 : 1;
	UPROPERTY()
	uint8 bBit3 : 1;
	UPROPERTY()
	uint8 bBit4 : 1;
	UPROPERTY()
	uint8 bBit5 : 1;
	UPROPERTY()
	uint8 bBit6 : 1;
	UPROPERTY()
	uint8 bBit7 : 1;
	UPROPERTY()
	uint8 bBit8 : 1;
	UPROPERTY()
	uint8 bBit9 : 1;

	UPROPERTY()
	bool bNativeBool = true;

	UPROPERTY()
	int32 ValueAfter = 32;
};

// Second partial on the same owner, so the two partials sit at different offsets
UPARTIAL(UBitfieldPartialObject)
struct FBitfieldOtherPartial
{
	GENERATED_BODY()

	FBitfieldOtherPartial()
		: bOtherBit(true)
	{
	}

	UPROPERTY()
	bool bOtherNativeBool = false;

	UPROPERTY()
	uint8 bOtherBit : 1;
};

UPARTIAL(UDerivedBitfieldPartialObject)
struct FDerivedBitfieldPartial
{
	GENERATED_BODY()

	FDerivedBitfieldPartial()
		: bDerivedBit(true)
	{
	}

	UPROPERTY()
	uint8 bDerivedBit : 1;

	UPROPERTY()
	bool bDerivedNativeBool = true;
};

// Replicated state, RPCs and events moved out of UPartialReplicationOwnerObject
UPARTIAL(UPartialReplicationOwnerObject)
struct FReplicatedPartial
{
	GENERATED_BODY()

	FReplicatedPartial()
	{
		PartialReplicatedArray[0] = 5;
		PartialReplicatedArray[1] = 6;
	}

	UPROPERTY(Replicated)
	int32 PartialReplicatedValue = 2;

	UPROPERTY()
	int32 PartialNotReplicatedValue = 4;

	UPROPERTY(ReplicatedUsing = OnRep_PartialNotifiedValue)
	int32 PartialNotifiedValue = 3;

	UPROPERTY(Replicated)
	int32 PartialReplicatedArray[2];

	int32 OnRepCount = 0;
	FString LastClientMessage;

	UFUNCTION()
	void OnRep_PartialNotifiedValue() { ++OnRepCount; }

	// Only compiled, since FoundationTests doesn't link NetCore. Checks that the macros find the owner's net fields of partial properties
	void SetPartialReplicatedValue(int32 NewValue)
	{
		PartialReplicatedValue = NewValue;
		MARK_PARTIAL_PROPERTY_DIRTY(PartialReplicatedValue);
	}

	void SetPartialReplicatedArray(int32 Index, int32 NewValue)
	{
		check(Index >= 0 && Index < UE_ARRAY_COUNT(PartialReplicatedArray));
		PartialReplicatedArray[Index] = NewValue;
		MARK_PARTIAL_PROPERTY_DIRTY_STATIC_ARRAY_INDEX(PartialReplicatedArray, Index);
	}

	void ResetPartialReplicatedArray()
	{
		PartialReplicatedArray[0] = PartialReplicatedArray[1] = 0;
		MARK_PARTIAL_PROPERTY_DIRTY_STATIC_ARRAY(PartialReplicatedArray);
	}

	UFUNCTION(Server, Reliable, WithValidation)
	void ServerSetValue(int32 NewValue);
	void ServerSetValue_Implementation(int32 NewValue) { PartialReplicatedValue = NewValue; }
	bool ServerSetValue_Validate(int32 NewValue) { return NewValue >= 0; }

	UFUNCTION(Client, Unreliable)
	void ClientNotify(const FString& Message);
	void ClientNotify_Implementation(const FString& Message) { LastClientMessage = Message; }

	UFUNCTION(BlueprintImplementableEvent, Category = "PartialTest")
	int32 OnPartialImplementableEvent(int32 Value);

	UFUNCTION(BlueprintNativeEvent, Category = "PartialTest")
	int32 GetPartialNativeEventValue(int32 Value) const;
	int32 GetPartialNativeEventValue_Implementation(int32 Value) const { return Value + PartialReplicatedValue + GetOwner().OwnerReplicatedValue; }

	void GetLifetimeReplicatedProps(TArray<FLifetimeProperty>& OutLifetimeProps) const
	{
		using ENetFields = UPartialReplicationOwnerObject::ENetFields_Private;
		OutLifetimeProps.Add(FLifetimeProperty((int32)ENetFields::PartialReplicatedValue));
		OutLifetimeProps.Add(FLifetimeProperty((int32)ENetFields::PartialNotifiedValue));
		OutLifetimeProps.Add(FLifetimeProperty((int32)ENetFields::PartialReplicatedArray_STATIC_ARRAY));
		OutLifetimeProps.Add(FLifetimeProperty((int32)ENetFields::PartialReplicatedArray_STATIC_ARRAY_END));
	}
};

// Sorts before FReplicatedPartial, and has a larger alignment, so its net fields check the order the runtime links partial properties in
UPARTIAL(UPartialReplicationOwnerObject)
struct FExtraReplicatedPartial
{
	GENERATED_BODY()

	UPROPERTY(Replicated)
	int64 ExtraReplicatedValue = 8;

	void GetLifetimeReplicatedProps(TArray<FLifetimeProperty>& OutLifetimeProps) const
	{
		OutLifetimeProps.Add(FLifetimeProperty((int32)UPartialReplicationOwnerObject::ENetFields_Private::ExtraReplicatedValue));
	}
};

UPARTIAL(UPartialFunctionKindsObject)
struct FFunctionKindsPartial
{
	GENERATED_BODY()

	DECLARE_DYNAMIC_MULTICAST_DELEGATE_OneParam(FOnNestedValueChanged, int32, NewValue);

	UPROPERTY()
	int32 Value = 0;

	int32 CallCount = 0;

	bool bPostInitPropertiesForwarded = false;

	UPROPERTY(Config)
	int32 ConfigValue = 5;

	// Only referenced from here, so GC must find it through the partial
	UPROPERTY()
	TObjectPtr<UObject> ReferencedObject;

	UPROPERTY(BlueprintAssignable, Category = "PartialTest")
	FTestPartialMulticastDelegate OnValueChanged;

	UPROPERTY(BlueprintAssignable, Category = "PartialTest")
	FOnNestedValueChanged OnNestedValueChanged;

	UE_DEPRECATED(5.8, "Only touched through reflection by the tests")
	UPROPERTY()
	int32 DeprecatedValue = 6;

	UPROPERTY()
	int32 OldValue_DEPRECATED = 7;

	UFUNCTION()
	static int32 StaticMultiply(int32 A, int32 B) { return A * B; }

	UFUNCTION(Exec)
	void ExecSetValue(int32 NewValue) { Value = NewValue; }

	UFUNCTION()
	void GetValues(int32& OutValue, int32& OutCallCount) const
	{
		OutValue = Value;
		OutCallCount = CallCount;
	}

	UFUNCTION()
	void DoubleInPlace(UPARAM(ref) int32& InOutValue) const { InOutValue *= 2; }

	// UHT doesn't allow overloaded UFUNCTIONs, but native overloads next to one are fine
	UFUNCTION()
	int32 Scale(int32 Factor) const { return Value * Factor; }
	float Scale(float Factor) const { return (float)Value * Factor; }

	UFUNCTION()
	void HandleValue(int32 NewValue)
	{
		Value = NewValue;
		++CallCount;
	}

	UFUNCTION()
	void HandleSimple() { ++CallCount; }

	void NativeHandleSimple() { ++CallCount; }
	void NativeHandleValue(int32 NewValue, int32 Payload) { Value = NewValue + Payload; ++CallCount; }
	int32 NativeGetValue() const { return Value; }
};

// Has no data, so it reports a size of zero, but still has lifetime hooks and a UFUNCTION
UPARTIAL(UFunctionOnlyPartialObject)
struct FFunctionOnlyPartial
{
	GENERATED_BODY()

	~FFunctionOnlyPartial()
	{
		++DestructCount;
	}

	void BeginDestroy()
	{
		++BeginDestroyCount;
	}

	UFUNCTION()
	int32 GetFunctionOnlyValue() const { return 42; }

	// Counted across all instances, since GC frees the partial before the test can look at it
	static inline int32 BeginDestroyCount = 0;
	static inline int32 DestructCount = 0;
};

// Constructed by an outlined default constructor before the constructor of its owner, which writes to it and creates its default subobject.
// Reads the owner in PostInitProperties. Exported as a whole, so UHT must not export its members (C2487)
UPARTIAL(UConstructedPartialObject)
struct FOUNDATIONTESTS_API FConstructedPartial
{
	GENERATED_BODY()

	FConstructedPartial();

	void PostInitProperties();

	UPROPERTY()
	int32 SeenOwnerCtorValue = 0;

	UPROPERTY()
	int32 OwnerWrittenValue = 0;

	int32 NativeValue = 1;

	UPROPERTY()
	TObjectPtr<UPartialDefaultSubobject> Subobject;
};

// Constructed with the FObjectInitializer of its owner before the owner's constructor, which creates its default subobject.
// The other lifecycle steps run right after the owner's, or right before it on destruction
UPARTIAL(ULifecyclePartialObject)
struct FLifecyclePartial
{
	GENERATED_BODY()

	// Parameters after the initializer can be taken when they have default arguments. UnusedTemplateParameter checks that UHT doesn't read the
	// commas in template arguments as more parameters
	FLifecyclePartial(const FObjectInitializer& ObjectInitializer, const TMap<int32, TPair<int32, int32>>* UnusedTemplateParameter = nullptr,
		const TCHAR* ConstructorEvent = TEXT("Partial.Constructor"))
		: bInitializerIsForOwner(ObjectInitializer.GetObj() == &GetOwner())
	{
		GetPartialLifecycleEvents().Add(ConstructorEvent);
	}

	void PostInitProperties()
	{
		GetPartialLifecycleEvents().Add(TEXT("Partial.PostInitProperties"));
	}

	void PostLoad()
	{
		GetPartialLifecycleEvents().Add(TEXT("Partial.PostLoad"));
	}

	void BeginDestroy()
	{
		GetPartialLifecycleEvents().Add(TEXT("Partial.BeginDestroy"));
	}

	UPROPERTY()
	TObjectPtr<UPartialDefaultSubobject> Subobject;

	// Written by the owner's constructors
	UPROPERTY()
	int32 OwnerWrittenValue = 0;

	bool bInitializerIsForOwner = false;
};

// Constructed in place of FLifecyclePartial with the constructor it inherits, and inherits its lifecycle functions
UPARTIAL(UDerivedLifecyclePartialObject)
struct FLifecycleOverridingPartial : public FLifecyclePartial
{
	GENERATED_BODY()

	using FLifecyclePartial::FLifecyclePartial;
};

// Partial of the subclass, which runs after the partials of the base class on the way up and before them on the way down
UPARTIAL(UDerivedLifecyclePartialObject)
struct FDerivedLifecyclePartial
{
	GENERATED_BODY()

	FDerivedLifecyclePartial()
	{
		GetPartialLifecycleEvents().Add(TEXT("DerivedPartial.Constructor"));
	}

	void PostInitProperties()
	{
		GetPartialLifecycleEvents().Add(TEXT("DerivedPartial.PostInitProperties"));
	}

	void PostLoad()
	{
		GetPartialLifecycleEvents().Add(TEXT("DerivedPartial.PostLoad"));
	}

	void BeginDestroy()
	{
		GetPartialLifecycleEvents().Add(TEXT("DerivedPartial.BeginDestroy"));
	}
};

// Members of a const class are made BlueprintReadOnly and its functions const, so the members of its partials must be too
UPARTIAL(UConstPartialOwnerObject)
struct FConstOwnerPartial
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadWrite, Category = "PartialTest")
	int32 PartialValue = 2;

	UFUNCTION(BlueprintCallable, Category = "PartialTest")
	void SetPartialValue(int32 NewValue)
	{
		PartialValue = NewValue;
	}
};

// The owner only inherits the Const flag, which is complete after the bases are resolved
UPARTIAL(UDerivedConstPartialOwnerObject)
struct FDerivedConstOwnerPartial
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadWrite, Category = "PartialTest")
	int32 DerivedPartialValue = 3;

	UFUNCTION(BlueprintCallable, Category = "PartialTest")
	void SetDerivedPartialValue(int32 NewValue)
	{
		DerivedPartialValue = NewValue;
	}
};

UPARTIAL(UInstancedPartialOwnerObject)
struct FInstancedReferencePartial
{
	GENERATED_BODY()

	UPROPERTY(Instanced)
	TObjectPtr<UInstancedPartialSubobject> Subobject;

	UPROPERTY(Instanced)
	TArray<TObjectPtr<UInstancedPartialSubobject>> Subobjects;
};

// Serialize, PreSave, GetAssetRegistryTags and IsReadyForFinishDestroy are called by the owner's overrides through UE::CoreUObject::Partials.
// The partials of a class are called in order of their names, so A before B, although A's alignment lays it out after B
UPARTIAL(UForwardingPartialObject)
struct FForwardingPartialA
{
	GENERATED_BODY()

	void Serialize(FArchive& Ar)
	{
		GetPartialLifecycleEvents().Add(TEXT("PartialA.Serialize"));
		Ar << Value;
	}

	void PreSave(FObjectPreSaveContext SaveContext)
	{
		GetPartialLifecycleEvents().Add(TEXT("PartialA.PreSave"));
		PreSaveFlags = SaveContext.GetSaveFlags();
	}

	void GetAssetRegistryTags(FAssetRegistryTagsContext Context) const
	{
		GetPartialLifecycleEvents().Add(TEXT("PartialA.GetAssetRegistryTags"));
		Context.AddTag(UObject::FAssetRegistryTag(TEXT("PartialAValue"), FString::FromInt(Value), UObject::FAssetRegistryTag::TT_Numerical));
	}

	bool IsReadyForFinishDestroy()
	{
		GetPartialLifecycleEvents().Add(TEXT("PartialA.IsReadyForFinishDestroy"));
		return bReadyForFinishDestroy;
	}

	alignas(16) int32 Value = 10;
	uint32 PreSaveFlags = 0;
	bool bReadyForFinishDestroy = true;
};

// Has no PreSave or GetAssetRegistryTags, so the owner's forwarding skips it for those
UPARTIAL(UForwardingPartialObject)
struct FForwardingPartialB
{
	GENERATED_BODY()

	void Serialize(FArchive& Ar)
	{
		GetPartialLifecycleEvents().Add(TEXT("PartialB.Serialize"));
		Ar << Value;
	}

	bool IsReadyForFinishDestroy()
	{
		GetPartialLifecycleEvents().Add(TEXT("PartialB.IsReadyForFinishDestroy"));
		return bReadyForFinishDestroy;
	}

	int32 Value = 20;
	bool bReadyForFinishDestroy = true;
};

// Constructed in place of FForwardingPartialA in objects of the subclass, so the base class's forwarding calls its Serialize.
// It inherits the PreSave of FForwardingPartialA
UPARTIAL(UDerivedForwardingPartialObject)
struct FForwardingOverridingPartial : public FForwardingPartialA
{
	GENERATED_BODY()

	void Serialize(FArchive& Ar)
	{
		GetPartialLifecycleEvents().Add(TEXT("OverridingA.Serialize"));
		Ar << Value;
	}
};

// Partial of the subclass, only called by the subclass's forwarding
UPARTIAL(UDerivedForwardingPartialObject)
struct FDerivedForwardingPartial
{
	GENERATED_BODY()

	void Serialize(FArchive& Ar)
	{
		GetPartialLifecycleEvents().Add(TEXT("DerivedPartial.Serialize"));
		Ar << Value;
	}

	int32 Value = 30;
};

// Creates its default subobject in CreateDefaultSubobjects, after its owner's constructors ran and still inside the construction of its
// owner, so the subobject is a default subobject like one the owner's constructor creates
UPARTIAL(USubobjectHookObject)
struct FSubobjectHookPartial
{
	GENERATED_BODY()

	void CreateDefaultSubobjects(const FObjectInitializer& ObjectInitializer)
	{
		GetPartialLifecycleEvents().Add(TEXT("HookPartial.CreateDefaultSubobjects"));
		// Optional, so subclasses of the owner can tell it not to create it
		Subobject = ObjectInitializer.CreateOptionalDefaultSubobject<UPartialHookSubobject>(&GetOwner(), TEXT("HookSubobject"));
	}

	UPROPERTY()
	TObjectPtr<UPartialHookSubobject> Subobject;
};

// Constructed in place of FSubobjectHookPartial in objects of the subclass, so its CreateDefaultSubobjects is called in place of the one it hides
UPARTIAL(UDerivedSubobjectHookObject)
struct FSubobjectHookOverridingPartial : public FSubobjectHookPartial
{
	GENERATED_BODY()

	void CreateDefaultSubobjects(const FObjectInitializer& ObjectInitializer)
	{
		GetPartialLifecycleEvents().Add(TEXT("OverridingHookPartial.CreateDefaultSubobjects"));
		FSubobjectHookPartial::CreateDefaultSubobjects(ObjectInitializer);
	}
};

// Partial of the subclass, which creates its subobject after the partials of the base class did
UPARTIAL(UDerivedSubobjectHookObject)
struct FDerivedSubobjectHookPartial
{
	GENERATED_BODY()

	void CreateDefaultSubobjects(const FObjectInitializer& ObjectInitializer)
	{
		GetPartialLifecycleEvents().Add(TEXT("DerivedHookPartial.CreateDefaultSubobjects"));
		DerivedSubobject = ObjectInitializer.CreateDefaultSubobject<UPartialHookSubobject>(&GetOwner(), TEXT("DerivedHookSubobject"));
	}

	UPROPERTY()
	TObjectPtr<UPartialHookSubobject> DerivedSubobject;
};
