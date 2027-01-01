// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Algo/Count.h"
#include "TestHarness.h"
#include "TestMacros/Assertions.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UObjectHash.h"
#include "UObject/UObjectPartials.h"
#include "UPartialTestClasses.h"
#include "UPartialTestPartials.h"
#include "UPartialCrossModuleTestPartials.h"
#include "PartialOnlyModulePartials.h"
#include "Serialization/MemoryWriter.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/ObjectReader.h"
#include "Serialization/ObjectWriter.h"
#include "Serialization/ObjectAndNameAsStringProxyArchive.h"
#include "Misc/ScopeExit.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/OutputDeviceNull.h"
#include "UObject/UnrealType.h"
#include "UObject/CoreNet.h"

// Tags a test as allowed to fail in constinit builds, for known gaps that only exist with constinit UObjects
#if UE_WITH_CONSTINIT_UOBJECT
#define UE_WITH_CONSTINIT_UOBJECT_MAYFAIL_TAG "[!mayfail]"
#else
#define UE_WITH_CONSTINIT_UOBJECT_MAYFAIL_TAG ""
#endif

namespace UE::PartialTests
{
	template<typename ClassType, typename PartialType>
	concept CCanGetPartial = requires(ClassType& Object) { Object.template GetPartial<PartialType>(); };

	// GetPartial only compiles on an object of the class the partial extends, or of a class derived from it
	static_assert(CCanGetPartial<UTestPartialObject, FTestObjectPartial>);
	static_assert(CCanGetPartial<const UDerivedTestPartialObject, FTestObjectPartial>);
	static_assert(CCanGetPartial<UDerivedDerivedTestPartialObject, FDerivedDerivedObjectPartial>);
	static_assert(CCanGetPartial<const UDerivedDerivedTestPartialObject, FDerivedDerivedObjectPartial>);
	static_assert(!CCanGetPartial<UTestPartialObject, FDerivedObjectPartial>);
	static_assert(!CCanGetPartial<const UTestPartialObject, FDerivedObjectPartial>);
	static_assert(!CCanGetPartial<UDerivedTestPartialObject, FDerivedDerivedObjectPartial>);
	static_assert(!CCanGetPartial<UPartialTestObject, FTestObjectPartial>);
	static_assert(!CCanGetPartial<const UPartialTestObject, FTestObjectPartial>);

	// Partials in another module than the class. The overriding one shares the memory of the one it overrides, but belongs to the derived class
	static_assert(CCanGetPartial<UCrossModulePartialOwnerObject, FCrossModulePartial>);
	static_assert(CCanGetPartial<UCrossModuleDerivedPartialOwnerObject, FCrossModuleOwnerModulePartial>);
	static_assert(CCanGetPartial<UCrossModuleDerivedPartialOwnerObject, FCrossModuleOverridingPartial>);
	static_assert(!CCanGetPartial<UCrossModulePartialOwnerObject, FCrossModuleOverridingPartial>);
}

TEST_CASE("Partials BasicAccess", "[CoreUObject][Partials][UHT]")
{
	CollectGarbage(RF_NoFlags);

	UTestPartialObject* TestObj = NewObject<UTestPartialObject>();
	CHECK(TestObj != nullptr);

	SECTION("Native property accessible")
	{
		CHECK(TestObj->NativeValue == 100);
	}
	SECTION("Partial accessible via GetPartial")
	{
		FTestObjectPartial& Partial = TestObj->GetPartial<FTestObjectPartial>();
		CHECK(Partial.PartialValue == 43);
		CHECK(Partial.PartialString == TEXT("PartialDefault"));
		CHECK(Partial.PartialArray.Num() == 3);
	}
	SECTION("Second partial accessible")
	{
		FSecondObjectPartial& Partial = TestObj->GetPartial<FSecondObjectPartial>();
		CHECK(Partial.PartialFloat == 3.14f);
		CHECK(Partial.bPartialBool == true);
	}
	SECTION("Partial properties can be modified")
	{
		FTestObjectPartial& Partial = TestObj->GetPartial<FTestObjectPartial>();
		Partial.PartialValue = 999;
		Partial.PartialString = TEXT("Modified");
	}

	TestObj->AddToRoot();
	CollectGarbage(RF_NoFlags);
	TestObj->RemoveFromRoot();  
	TWeakObjectPtr<UTestPartialObject> Weak = TestObj;
	CollectGarbage(RF_NoFlags);
	CHECK(!Weak.IsValid());
}

TEST_CASE("Partials Inheritance", "[CoreUObject][Partials][UHT]")
{
	UDerivedTestPartialObject* DerivedObj = NewObject<UDerivedTestPartialObject>();

	SECTION("Native properties from base and derived accessible")
	{
		CHECK(DerivedObj->NativeValue == 100);
		CHECK(DerivedObj->DerivedValue == 200);
	}
	SECTION("Base class partials accessible from derived instance")
	{
		FTestObjectPartial& Partial = DerivedObj->GetPartial<FTestObjectPartial>();
		CHECK(Partial.PartialValue == 43);
		CHECK(Partial.PartialString == TEXT("PartialDefault"));
		CHECK(Partial.PartialArray.Num() == 3);
		CHECK(Partial.PartialArray[0] == 1);
		CHECK(Partial.PartialArray[1] == 2);
		CHECK(Partial.PartialArray[2] == 3);

		FSecondObjectPartial& SecondPartial = DerivedObj->GetPartial<FSecondObjectPartial>();
		CHECK(SecondPartial.PartialFloat == 3.14f);
	}
	SECTION("Derived class partial accessible")
	{
		FDerivedObjectPartial& DerivedPartial = DerivedObj->GetPartial<FDerivedObjectPartial>();
		CHECK(DerivedPartial.DerivedPartialValue == 999);
	}
}

TEST_CASE("Partial Properties", "[CoreUObject][Partials][UHT]")
{
	UTestPartialObject* TestObj = NewObject<UTestPartialObject>();
	UClass* TestClass = TestObj->GetClass();

	SECTION("Partial properties are in class property list")
	{
		CHECK(TestClass->FindPropertyByName(FName("PartialValue")) != nullptr);
		CHECK(TestClass->FindPropertyByName(FName("PartialString")) != nullptr);
		CHECK(TestClass->FindPropertyByName(FName("PartialArray")) != nullptr);
	}

	SECTION("Partial properties have correct types")
	{
		CHECK(TestClass->FindPropertyByName(FName("PartialValue"))->IsA<FIntProperty>());
		CHECK(TestClass->FindPropertyByName(FName("PartialString"))->IsA<FStrProperty>());
		CHECK(TestClass->FindPropertyByName(FName("PartialArray"))->IsA<FArrayProperty>());
	}

	SECTION("Partial properties can be accessed via property system")
	{
		FProperty* PartialValueProp = TestClass->FindPropertyByName(FName("PartialValue"));
		CHECK(PartialValueProp);
		void* ValuePtr = PartialValueProp->ContainerPtrToValuePtr<void>(TestObj);
		int32 Value = *(int32*)ValuePtr;
		CHECK(Value == 43);
		*(int32*)ValuePtr = 777;
		CHECK(TestObj->GetPartial<FTestObjectPartial>().PartialValue == 777);
	}
}

TEST_CASE("Partial AdvancedContainers", "[CoreUObject][Partials][UHT]")
{
	UTestPartialObject* TestObj = NewObject<UTestPartialObject>();

	SECTION("Map partial property accessible")
	{
		FAdvancedContainerPartial& Partial = TestObj->GetPartial<FAdvancedContainerPartial>();
		CHECK(Partial.PartialMap.Num() == 2);
		CHECK(Partial.PartialMap.Contains(1));
		CHECK(Partial.PartialMap.Contains(2));
		CHECK(Partial.PartialMap[1] == TEXT("One"));
		CHECK(Partial.PartialMap[2] == TEXT("Two"));
	}

	SECTION("Set partial property accessible")
	{
		FAdvancedContainerPartial& Partial = TestObj->GetPartial<FAdvancedContainerPartial>();
		CHECK(Partial.PartialSet.Num() == 3);
		CHECK(Partial.PartialSet.Contains(10));
		CHECK(Partial.PartialSet.Contains(20));
		CHECK(Partial.PartialSet.Contains(30));
	}

	SECTION("Enum partial property accessible")
	{
		FAdvancedContainerPartial& Partial = TestObj->GetPartial<FAdvancedContainerPartial>();
		CHECK(Partial.PartialEnum == ETestPartialEnum::ValueA);
		Partial.PartialEnum = ETestPartialEnum::ValueC;
		CHECK(TestObj->GetPartial<FAdvancedContainerPartial>().PartialEnum == ETestPartialEnum::ValueC);
	}

	SECTION("Map property is in class property list")
	{
		FProperty* MapProp = TestObj->GetClass()->FindPropertyByName(FName("PartialMap"));
		CHECK(MapProp != nullptr);
		CHECK(MapProp->IsA<FMapProperty>());
	}

	SECTION("Set property is in class property list")
	{
		FProperty* SetProp = TestObj->GetClass()->FindPropertyByName(FName("PartialSet"));
		CHECK(SetProp != nullptr);
		CHECK(SetProp->IsA<FSetProperty>());
	}

	SECTION("Enum property is in class property list")
	{
		UClass* TestClass = TestObj->GetClass();
		FProperty* EnumProp = TestClass->FindPropertyByName(FName("PartialEnum"));
		CHECK(EnumProp != nullptr);
		CHECK(EnumProp->IsA<FEnumProperty>());
	}
}

TEST_CASE("Partial PropertySerialization", "[CoreUObject][Partials][UHT]")
{
	UTestPartialObject* TestObj = NewObject<UTestPartialObject>();

	FTestObjectPartial& Partial = TestObj->GetPartial<FTestObjectPartial>();
	Partial.PartialValue = 12345;
	Partial.PartialString = TEXT("SerializedValue");
	Partial.PartialArray.Empty();
	Partial.PartialArray.Add(99);
	Partial.PartialArray.Add(88);
	Partial.PartialArray.Add(77);

	SECTION("Partial properties can be serialized via property system")
	{
		UClass* TestClass = TestObj->GetClass();

		// Serialize int property
		FProperty* IntProp = TestClass->FindPropertyByName(FName("PartialValue"));
		CHECK(IntProp != nullptr);

		TArray<uint8> IntData;
		FMemoryWriter IntWriter(IntData);
		void* IntValuePtr = IntProp->ContainerPtrToValuePtr<void>(TestObj);
		IntProp->SerializeItem(FStructuredArchiveFromArchive(IntWriter).GetSlot(), IntValuePtr);
		CHECK(IntData.Num() > 0);

		// Deserialize to verify
		FMemoryReader IntReader(IntData);
		int32 DeserializedInt = 0;
		IntProp->SerializeItem(FStructuredArchiveFromArchive(IntReader).GetSlot(), &DeserializedInt);
		CHECK(DeserializedInt == 12345);
	}

	SECTION("Partial string properties can be serialized")
	{
		UClass* TestClass = TestObj->GetClass();
		FProperty* StringProp = TestClass->FindPropertyByName(FName("PartialString"));
		CHECK(StringProp != nullptr);

		TArray<uint8> StringData;
		FMemoryWriter StringWriter(StringData);
		void* StringValuePtr = StringProp->ContainerPtrToValuePtr<void>(TestObj);
		StringProp->SerializeItem(FStructuredArchiveFromArchive(StringWriter).GetSlot(), StringValuePtr);
		CHECK(StringData.Num() > 0);
	}

	SECTION("Partial array properties can be serialized")
	{
		UClass* TestClass = TestObj->GetClass();
		FProperty* ArrayProp = TestClass->FindPropertyByName(FName("PartialArray"));
		CHECK(ArrayProp != nullptr);

		TArray<uint8> ArrayData;
		FMemoryWriter ArrayWriter(ArrayData);
		void* ArrayValuePtr = ArrayProp->ContainerPtrToValuePtr<void>(TestObj);
		ArrayProp->SerializeItem(FStructuredArchiveFromArchive(ArrayWriter).GetSlot(), ArrayValuePtr);
		CHECK(ArrayData.Num() > 0);
	}
}

TEST_CASE("Partial AdvancedTypes", "[CoreUObject][Partials][UHT]")
{
	UTestPartialObject* TestObj = NewObject<UTestPartialObject>();
	CHECK(TestObj != nullptr);

	SECTION("UClass* Partial property accessible")
	{
		FAdvancedTypesPartial& Partial = TestObj->GetPartial<FAdvancedTypesPartial>();
		CHECK(Partial.PartialClass == nullptr);
		Partial.PartialClass = UObject::StaticClass();
		CHECK(Partial.PartialClass == UObject::StaticClass());
		CHECK(TestObj->GetPartial<FAdvancedTypesPartial>().PartialClass == UObject::StaticClass());
	}

	SECTION("uint16 Partial property accessible")
	{
		FAdvancedTypesPartial& Partial = TestObj->GetPartial<FAdvancedTypesPartial>();
		CHECK(Partial.PartialUInt16 == 12345);
		Partial.PartialUInt16 = 54321;
	}

	SECTION("uint64 Partial property accessible")
	{
		FAdvancedTypesPartial& Partial = TestObj->GetPartial<FAdvancedTypesPartial>();
		CHECK(Partial.PartialUInt64 == 9876543210);
		Partial.PartialUInt64 = 1234567890123;
	}

	SECTION("Delegate Partial property accessible")
	{
		FAdvancedTypesPartial& Partial = TestObj->GetPartial<FAdvancedTypesPartial>();
		CHECK(!Partial.PartialDelegate.IsBound());
	}

	SECTION("Class property is in class property list")
	{
		UClass* TestClass = TestObj->GetClass();
		FProperty* ClassProp = TestClass->FindPropertyByName(FName("PartialClass"));
		CHECK(ClassProp != nullptr);
		CHECK(ClassProp->IsA<FClassProperty>());
	}

	SECTION("uint16 property is in class property list")
	{
		UClass* TestClass = TestObj->GetClass();
		FProperty* UInt16Prop = TestClass->FindPropertyByName(FName("PartialUInt16"));
		CHECK(UInt16Prop != nullptr);
		CHECK(UInt16Prop->IsA<FUInt16Property>());
	}

	SECTION("uint64 property is in class property list")
	{
		UClass* TestClass = TestObj->GetClass();
		FProperty* UInt64Prop = TestClass->FindPropertyByName(FName("PartialUInt64"));
		CHECK(UInt64Prop != nullptr);
		CHECK(UInt64Prop->IsA<FUInt64Property>());
	}

	SECTION("Delegate property is in class property list")
	{
		UClass* TestClass = TestObj->GetClass();
		FProperty* DelegateProp = TestClass->FindPropertyByName(FName("PartialDelegate"));
		CHECK(DelegateProp != nullptr);
		CHECK(DelegateProp->IsA<FDelegateProperty>());
	}

	SECTION("Multicast delegate property is in class property list")
	{
		UClass* TestClass = TestObj->GetClass();
		FProperty* MulticastProp = TestClass->FindPropertyByName(FName("PartialMulticastDelegate"));
		CHECK(MulticastProp != nullptr);
		CHECK(MulticastProp->IsA<FMulticastDelegateProperty>());
	}
}

TEST_CASE("Partial GetOwner", "[CoreUObject][Partials][GetOwner]")
{
	UTestPartialObject* TestObj = NewObject<UTestPartialObject>();
	TestObj->NativeValue = 12345;

	SECTION("GetOwner() returns correct object reference")
	{
		FTestObjectPartial& Partial = TestObj->GetPartial<FTestObjectPartial>();
		UTestPartialObject& Owner = Partial.GetOwner();
		CHECK(&Owner == TestObj);
		CHECK(Owner.NativeValue == 12345);
	}

	SECTION("GetOwner() const returns correct object reference")
	{
		const FTestObjectPartial& Partial = TestObj->GetPartial<FTestObjectPartial>();
		const UTestPartialObject& Owner = Partial.GetOwner();
		CHECK(&Owner == TestObj);
		CHECK(Owner.NativeValue == 12345);
	}

	SECTION("GetOwner() allows modifying owner properties")
	{
		FTestObjectPartial& Partial = TestObj->GetPartial<FTestObjectPartial>();
		Partial.GetOwner().NativeValue = 99999;
		CHECK(TestObj->NativeValue == 99999);
	}

	SECTION("Multiple Partials can access same owner")
	{
		FTestObjectPartial& Partial1 = TestObj->GetPartial<FTestObjectPartial>();
		FSecondObjectPartial& Partial2 = TestObj->GetPartial<FSecondObjectPartial>();
		CHECK(&Partial1.GetOwner() == TestObj);
		CHECK(&Partial2.GetOwner() == TestObj);
		CHECK(&Partial1.GetOwner() == &Partial2.GetOwner());
	}

	SECTION("GetOwner() works with derived classes")
	{
		UDerivedTestPartialObject* DerivedObj = NewObject<UDerivedTestPartialObject>();
		DerivedObj->NativeValue = 111;
		DerivedObj->DerivedValue = 222;
		FDerivedObjectPartial& DerivedPartial = DerivedObj->GetPartial<FDerivedObjectPartial>();
		UDerivedTestPartialObject& Owner = DerivedPartial.GetOwner();
		CHECK(&Owner == DerivedObj);
		CHECK(Owner.NativeValue == 111);
		CHECK(Owner.DerivedValue == 222);
	}
}

TEST_CASE("Partials UFunctions", "[CoreUObject][Partials][UFunctions]")
{
	UTestPartialObject* TestObj = NewObject<UTestPartialObject>();
	TestObj->NativeValue = 100;

	SECTION("Functions are discoverable via FindFunction")
	{
		UClass* Class = TestObj->GetClass();
		CHECK(Class->FindFunctionByName(FName("IncrementCounter")));
		CHECK(Class->FindFunctionByName(FName("GetCounter")));
		CHECK(Class->FindFunctionByName(FName("AddNumbers")));
		CHECK(Class->FindFunctionByName(FName("SetOwnerValue")));
	}

	SECTION("Function with no parameters can be called via ProcessEvent")
	{
		FTestFunctionPartial& Partial = TestObj->GetPartial<FTestFunctionPartial>();
		CHECK(Partial.FunctionCallCount == 0);
		UFunction* IncrementFunc = TestObj->GetClass()->FindFunctionByName(FName("IncrementCounter"));
		CHECK(IncrementFunc != nullptr);
		TestObj->ProcessEvent(IncrementFunc, nullptr);
		CHECK(Partial.FunctionCallCount == 1);
		TestObj->ProcessEvent(IncrementFunc, nullptr);
		CHECK(Partial.FunctionCallCount == 2);
	}

	SECTION("Function with return value can be called via ProcessEvent")
	{
		FTestFunctionPartial& Partial = TestObj->GetPartial<FTestFunctionPartial>();
		CHECK(Partial.FunctionCallCount == 0);
		Partial.FunctionCallCount = 42;
		UFunction* GetCounterFunc = TestObj->GetClass()->FindFunctionByName(FName("GetCounter"));
		CHECK(GetCounterFunc != nullptr);
		struct { int32 ReturnValue; } Params;
		TestObj->ProcessEvent(GetCounterFunc, &Params);
		CHECK(Params.ReturnValue == 42);
	}

	SECTION("Function with parameters can be called via ProcessEvent")
	{
		UFunction* AddNumbersFunc = TestObj->GetClass()->FindFunctionByName(FName("AddNumbers"));
		CHECK(AddNumbersFunc != nullptr);
		struct { int32 A; int32 B; int32 ReturnValue; } Params;
		Params.A = 15;
		Params.B = 27;
		Params.ReturnValue = 0;
		TestObj->ProcessEvent(AddNumbersFunc, &Params);
		CHECK(Params.ReturnValue == 42);
	}

	SECTION("Function can modify owner via GetOwner()")
	{
		CHECK(TestObj->NativeValue == 100);
		UFunction* SetOwnerValueFunc = TestObj->GetClass()->FindFunctionByName(FName("SetOwnerValue"));
		CHECK(SetOwnerValueFunc != nullptr);
		struct { int32 NewValue; } Params;
		Params.NewValue = 999;
		TestObj->ProcessEvent(SetOwnerValueFunc, &Params);
		CHECK(TestObj->NativeValue == 999);
	}
}

TEST_CASE("Partials OutlinedUFunctions", "[CoreUObject][Partials][UFunctions][Outlined]")
{
	UTestPartialObject* TestObj = NewObject<UTestPartialObject>();
	TestObj->NativeValue = 200;

	SECTION("Outlined Partial functions are discoverable via FindFunction")
	{
		UClass* Class = TestObj->GetClass();
		CHECK(Class->FindFunctionByName(FName("GetStoredValue")));
		CHECK(Class->FindFunctionByName(FName("SetStoredValue")));
		CHECK(Class->FindFunctionByName(FName("MultiplyStoredValue")));
		CHECK(Class->FindFunctionByName(FName("GetOwnerNativeValue")));
	}

	SECTION("Outlined Partial function with return value can be called via ProcessEvent")
	{
		FTestOutlinedFunctionPartial& Partial = TestObj->GetPartial<FTestOutlinedFunctionPartial>();
		CHECK(Partial.StoredValue == 42);
		UFunction* GetStoredValueFunc = TestObj->GetClass()->FindFunctionByName(FName("GetStoredValue"));
		CHECK(GetStoredValueFunc != nullptr);
		struct { int32 ReturnValue; } Params;
		TestObj->ProcessEvent(GetStoredValueFunc, &Params);
		CHECK(Params.ReturnValue == 42);
	}

	SECTION("Outlined Partial function with parameter can modify Partial state")
	{
		FTestOutlinedFunctionPartial& Partial = TestObj->GetPartial<FTestOutlinedFunctionPartial>();
		CHECK(Partial.StoredValue == 42);
		UFunction* SetStoredValueFunc = TestObj->GetClass()->FindFunctionByName(FName("SetStoredValue"));
		CHECK(SetStoredValueFunc != nullptr);
		struct { int32 NewValue; } Params;
		Params.NewValue = 123;
		TestObj->ProcessEvent(SetStoredValueFunc, &Params);
		CHECK(Partial.StoredValue == 123);
	}

	SECTION("Outlined Partial function with parameter and return value works via ProcessEvent")
	{
		FTestOutlinedFunctionPartial& Partial = TestObj->GetPartial<FTestOutlinedFunctionPartial>();
		Partial.StoredValue = 10;
		UFunction* MultiplyFunc = TestObj->GetClass()->FindFunctionByName(FName("MultiplyStoredValue"));
		CHECK(MultiplyFunc != nullptr);
		struct { int32 Multiplier; int32 ReturnValue; } Params;
		Params.Multiplier = 5;
		Params.ReturnValue = 0;
		TestObj->ProcessEvent(MultiplyFunc, &Params);
		CHECK(Params.ReturnValue == 50);
		CHECK(Partial.StoredValue == 50);
	}

	SECTION("Outlined Partial function can access owner via GetOwner()")
	{
		TestObj->NativeValue = 200;
		UFunction* GetOwnerNativeValueFunc = TestObj->GetClass()->FindFunctionByName(FName("GetOwnerNativeValue"));
		CHECK(GetOwnerNativeValueFunc != nullptr);
		struct { int32 ReturnValue; } Params;
		TestObj->ProcessEvent(GetOwnerNativeValueFunc, &Params);
		CHECK(Params.ReturnValue == 200);
	}
}

TEST_CASE("Partials BlueprintCallable", "[CoreUObject][Partials][UHT][Blueprint]")
{
	UBlueprintablePartialObject* TestObj = NewObject<UBlueprintablePartialObject>(GetTransientPackage(), "TestBPObject");

	SECTION("BlueprintCallable Partial functions are discoverable via FindFunction")
	{
		UClass* Class = UBlueprintablePartialObject::StaticClass();
		CHECK(Class->FindFunctionByName(FName("IncrementBPCounter")));
		CHECK(Class->FindFunctionByName(FName("GetBPCounter")));
		CHECK(Class->FindFunctionByName(FName("MultiplyBP")));
		CHECK(Class->FindFunctionByName(FName("SetOwnerBlueprintValue")));
		CHECK(Class->FindFunctionByName(FName("GetOwnerBlueprintValue")));
	}

	SECTION("BlueprintCallable Partial function has correct flags")
	{
		UFunction* IncrementFunc = TestObj->GetClass()->FindFunctionByName(FName("IncrementBPCounter"));
		CHECK(IncrementFunc->HasAnyFunctionFlags(FUNC_BlueprintCallable));
	}

	SECTION("BlueprintPure Partial function has correct flags")
	{
		UFunction* GetCounterFunc = TestObj->GetClass()->FindFunctionByName(FName("GetBPCounter"));
		CHECK(GetCounterFunc->HasAnyFunctionFlags(FUNC_BlueprintCallable));
		CHECK(GetCounterFunc->HasAnyFunctionFlags(FUNC_BlueprintPure));
	}

	SECTION("Const BlueprintCallable Partial function with outputs is BlueprintPure")
	{
		UFunction* AutoPureFunc = TestObj->GetClass()->FindFunctionByName(FName("GetBPCounterAutoPure"));
		REQUIRE(AutoPureFunc != nullptr);
		CHECK(AutoPureFunc->HasAllFunctionFlags(FUNC_BlueprintCallable | FUNC_BlueprintPure | FUNC_Const));

		UFunction* ForcedImpureFunc = TestObj->GetClass()->FindFunctionByName(FName("GetBPCounterForcedImpure"));
		REQUIRE(ForcedImpureFunc != nullptr);
		CHECK(ForcedImpureFunc->HasAllFunctionFlags(FUNC_BlueprintCallable | FUNC_Const));
		CHECK(!ForcedImpureFunc->HasAnyFunctionFlags(FUNC_BlueprintPure));
	}

	SECTION("BlueprintCallable Partial function works via ProcessEvent")
	{
		FBlueprintFunctionPartial& Partial = TestObj->GetPartial<FBlueprintFunctionPartial>();
		CHECK(Partial.Counter == 0);
		UFunction* IncrementFunc = TestObj->GetClass()->FindFunctionByName(FName("IncrementBPCounter"));
		TestObj->ProcessEvent(IncrementFunc, nullptr);
		CHECK(Partial.Counter == 1);
		TestObj->ProcessEvent(IncrementFunc, nullptr);
		CHECK(Partial.Counter == 2);
	}

	SECTION("BlueprintPure Partial function with return value works via ProcessEvent")
	{
		FBlueprintFunctionPartial& Partial = TestObj->GetPartial<FBlueprintFunctionPartial>();
		Partial.Counter = 42;
		UFunction* GetCounterFunc = TestObj->GetClass()->FindFunctionByName(FName("GetBPCounter"));
		struct { int32 ReturnValue; } Params;
		Params.ReturnValue = 0;
		TestObj->ProcessEvent(GetCounterFunc, &Params);
		CHECK(Params.ReturnValue == 42);
	}

	SECTION("BlueprintCallable Partial function with parameters and return value works")
	{
		UFunction* MultiplyFunc = TestObj->GetClass()->FindFunctionByName(FName("MultiplyBP"));
		struct { int32 A; int32 B; int32 ReturnValue; } Params;
		Params.A = 7;
		Params.B = 8;
		Params.ReturnValue = 0;
		TestObj->ProcessEvent(MultiplyFunc, &Params);
		CHECK(Params.ReturnValue == 56);
	}

	SECTION("BlueprintCallable Partial function can access and modify owner")
	{
		TestObj->BlueprintValue = 100;
		UFunction* SetOwnerFunc = TestObj->GetClass()->FindFunctionByName(FName("SetOwnerBlueprintValue"));
		struct { int32 NewValue; } Params;
		Params.NewValue = 999;
		TestObj->ProcessEvent(SetOwnerFunc, &Params);
		CHECK(TestObj->BlueprintValue == 999);
	}

	SECTION("BlueprintPure Partial function can read owner value")
	{
		TestObj->BlueprintValue = 777;
		UFunction* GetOwnerFunc = TestObj->GetClass()->FindFunctionByName(FName("GetOwnerBlueprintValue"));
		struct { int32 ReturnValue; } Params;
		Params.ReturnValue = 0;
		TestObj->ProcessEvent(GetOwnerFunc, &Params);
		CHECK(Params.ReturnValue == 777);
	}
}

TEST_CASE("Partials Lifecycle", "[CoreUObject][Partials][UHT]")
{
	SECTION("Partial constructors are called for CDO")
	{
		UClass* TestClass = UTestPartialObject::StaticClass();
		UObject* CDO = TestClass->GetDefaultObject();
		CHECK(CDO != nullptr);
		UTestPartialObject* TestCDO = Cast<UTestPartialObject>(CDO);
		CHECK(TestCDO != nullptr);
		FTestObjectPartial& Partial = TestCDO->GetPartial<FTestObjectPartial>();
		CHECK(Partial.PartialValue == 43);
		CHECK(Partial.PartialString == TEXT("PartialDefault"));
		CHECK(Partial.PartialArray.Num() == 3);
		CHECK(Partial.PartialArray[0] == 1);
		CHECK(Partial.PartialArray[1] == 2);
		CHECK(Partial.PartialArray[2] == 3);
	}

	SECTION("Partial destructors are called when object is destroyed")
	{
		FName PackageName = MakeUniqueObjectName(nullptr, UPackage::StaticClass(), FName("/Memory/DestructorTest"));
		UPackage* Package = NewObject<UPackage>(nullptr, UPackage::StaticClass(), PackageName);
		{
			UTestPartialObject* TestObj = NewObject<UTestPartialObject>(Package, "TestObject");
			CHECK(TestObj != nullptr);
			FAdvancedContainerPartial& Partial = TestObj->GetPartial<FAdvancedContainerPartial>();
			Partial.PartialMap.Add(1, TEXT("Test"));
			Partial.PartialSet.Add(42);
		}
		Package->MarkAsGarbage();
	}
}

// ============================================================================
// Property Merging Tests - verify properties are added to UClass correctly
// ============================================================================

TEST_CASE("Partials PropertyMerging", "[CoreUObject][Partials][UHT]")
{
	UClass* TestClass = UTestPartialObject::StaticClass();

	SECTION("Partial properties added to UClass property list")
	{
		int32 PropertyCount = 0;
		for (FField* Field = TestClass->ChildProperties; Field; Field = Field->Next)
		{
			if (CastField<FProperty>(Field))
			{
				PropertyCount++;
			}
		}
		CHECK(PropertyCount > 4);

		bool bFoundPartialValue = false;
		bool bFoundPartialString = false;
		bool bFoundPartialArray = false;
		for (FField* Field = TestClass->ChildProperties; Field; Field = Field->Next)
		{
			if (FProperty* Prop = CastField<FProperty>(Field))
			{
				FString PropName = Prop->GetName();
				if (PropName == TEXT("PartialValue")) bFoundPartialValue = true;
				if (PropName == TEXT("PartialString")) bFoundPartialString = true;
				if (PropName == TEXT("PartialArray")) bFoundPartialArray = true;
			}
		}
		CHECK(bFoundPartialValue);
		CHECK(bFoundPartialString);
		CHECK(bFoundPartialArray);
	}

	SECTION("Partial properties can be found by name")
	{
		FProperty* PartialValueProp = TestClass->FindPropertyByName(FName("PartialValue"));
		CHECK(PartialValueProp != nullptr);
		CHECK(PartialValueProp->IsA<FIntProperty>());
		FProperty* PartialStringProp = TestClass->FindPropertyByName(FName("PartialString"));
		CHECK(PartialStringProp != nullptr);
		CHECK(PartialStringProp->IsA<FStrProperty>());
		FProperty* PartialArrayProp = TestClass->FindPropertyByName(FName("PartialArray"));
		CHECK(PartialArrayProp != nullptr);
		CHECK(PartialArrayProp->IsA<FArrayProperty>());
	}

	SECTION("Partial properties have correct offsets for reflection")
	{
		UTestPartialObject* TestObj = NewObject<UTestPartialObject>();
		FProperty* PartialValueProp = TestClass->FindPropertyByName(FName("PartialValue"));
		void* PropValuePtr = PartialValueProp->ContainerPtrToValuePtr<void>(TestObj);
		int32* ValuePtr = static_cast<int32*>(PropValuePtr);
		FTestObjectPartial& Partial = TestObj->GetPartial<FTestObjectPartial>();
		CHECK(*ValuePtr == Partial.PartialValue);
		CHECK(*ValuePtr == 43); // Default value from constructor
	}

	SECTION("Derived class includes base class Partial properties")
	{
		UClass* DerivedClass = UDerivedTestPartialObject::StaticClass();
		UClass* BaseClass = UTestPartialObject::StaticClass();
		FProperty* BasePartialValue = DerivedClass->FindPropertyByName(FName("PartialValue"));
		FProperty* DerivedPartialValue = DerivedClass->FindPropertyByName(FName("DerivedPartialValue"));
		CHECK(DerivedClass->GetPropertiesSize() > BaseClass->GetPropertiesSize());
	}
}

// Some build targets aren't configured to support UPS in low-level test runs and will assert at runtime.
extern bool CanUseUnversionedPropertySerialization(const ITargetPlatform* Target);

TEST_CASE("Partials ObjectDuplication", "[CoreUObject][Partials][UHT]")
{
	UTestPartialObject* SourceObj = NewObject<UTestPartialObject>(GetTransientPackage(), "SourceObject");
	SourceObj->NativeValue = 12345;
	FTestObjectPartial& SourcePartial = SourceObj->GetPartial<FTestObjectPartial>();
	SourcePartial.PartialValue = 99999;
	SourcePartial.PartialString = TEXT("DuplicationTest");
	UTestPartialObject* DuplicatedObj = NewObject<UTestPartialObject>(GetTransientPackage(), "DuplicatedObject");
	CHECK(DuplicatedObj != nullptr);
	CHECK(DuplicatedObj != SourceObj);
	DuplicatedObj->NativeValue = SourceObj->NativeValue;
	FTestObjectPartial& DupPartial = DuplicatedObj->GetPartial<FTestObjectPartial>();
	DupPartial.PartialValue = SourcePartial.PartialValue;
	DupPartial.PartialString = SourcePartial.PartialString;

	// DuplicateObject uses UPS
	if (!CanUseUnversionedPropertySerialization(nullptr))
	{
		SKIP("This target has unversioned property serialization off.");
	}

	SECTION("DuplicateObject copies partial properties")
	{
		SourcePartial.PartialArray = { 7, 8 };
		SourceObj->GetPartial<FSecondObjectPartial>().PartialFloat = 2.5f;

		UTestPartialObject* Copy = DuplicateObject<UTestPartialObject>(SourceObj, GetTransientPackage(), "DuplicateObjectCopy");
		REQUIRE(Copy != nullptr);
		CHECK(Copy != SourceObj);
		CHECK(Copy->NativeValue == 12345);

		FTestObjectPartial& CopyPartial = Copy->GetPartial<FTestObjectPartial>();
		CHECK(&CopyPartial.GetOwner() == Copy);
		CHECK(CopyPartial.PartialValue == 99999);
		CHECK(CopyPartial.PartialString == TEXT("DuplicationTest"));
		CHECK(CopyPartial.PartialArray == TArray<int32>{ 7, 8 });
		CHECK(Copy->GetPartial<FSecondObjectPartial>().PartialFloat == 2.5f);

		// The copy owns its own partial memory
		CopyPartial.PartialValue = 1;
		CHECK(SourcePartial.PartialValue == 99999);
	}

	CollectGarbage(RF_NoFlags);
}

TEST_CASE("Partials InheritanceWithoutPartialAttribute", "[CoreUObject][Partials][UHT]")
{
	UDerivedDerivedTestPartialObject* DerivedDerivedObj = NewObject<UDerivedDerivedTestPartialObject>(GetTransientPackage(), "DerivedDerivedObject");

	SECTION("Native properties from all levels accessible")
	{
		CHECK(DerivedDerivedObj->NativeValue == 100);
		CHECK(DerivedDerivedObj->DerivedValue == 200);
	}

	SECTION("Grandparent class Partials should be accessible (CURRENTLY FAILS)")
	{
		FTestObjectPartial& BasePartial = DerivedDerivedObj->GetPartial<FTestObjectPartial>();
		CHECK(BasePartial.PartialValue == 43);
		CHECK(BasePartial.PartialString == TEXT("PartialDefault"));
		CHECK(BasePartial.PartialArray.Num() == 3);
	}

	SECTION("Parent class Partials should be accessible (CURRENTLY FAILS)")
	{
		FDerivedObjectPartial& DerivedPartial = DerivedDerivedObj->GetPartial<FDerivedObjectPartial>();
		CHECK(DerivedPartial.DerivedPartialValue == 999);
	}

	SECTION("Partial of a class without the Partial attribute should be accessible")
	{
		CHECK(DerivedDerivedObj->GetPartial<FDerivedDerivedObjectPartial>().DerivedDerivedPartialValue == 777);

		const TObjectPtr<UDerivedDerivedTestPartialObject> ObjectPtr = DerivedDerivedObj;
		CHECK(&ObjectPtr->GetPartial<FDerivedDerivedObjectPartial>() == &DerivedDerivedObj->GetPartial<FDerivedDerivedObjectPartial>());
	}

	SECTION("Partial properties should appear in reflection")
	{
		UClass* Class = DerivedDerivedObj->GetClass();
		FProperty* PartialValueProp = Class->FindPropertyByName(FName("PartialValue"));
		CHECK(PartialValueProp != nullptr);
		FProperty* DerivedPartialValueProp = Class->FindPropertyByName(FName("DerivedPartialValue"));
		CHECK(DerivedPartialValueProp != nullptr);
	}
}

TEST_CASE("Partials PartialProperties", "[CoreUObject][Serialization][Partials]")
{
	if (!CanUseUnversionedPropertySerialization(nullptr))
	{
		SKIP("This target has unversioned property serialization off.");
	}

	USerializationTestObject* OriginalObj = NewObject<USerializationTestObject>();
	OriginalObj->NativeProperty = 123;
	OriginalObj->NativeString = TEXT("Modified");

	FSerializationTestPartial& Partial = OriginalObj->GetPartial<FSerializationTestPartial>();
	Partial.PartialInt = 456;
	Partial.PartialString = TEXT("ModifiedPartial");
	Partial.PartialArray = {10, 20, 30, 40};
	Partial.PartialOptional = 777;

	SECTION("Unversioned serialization preserves partial properties")
	{
		TArray<uint8> SaveData;
		FMemoryWriter Writer(SaveData);
		Writer.SetUseUnversionedPropertySerialization(true);
		OriginalObj->Serialize(Writer);
		USerializationTestObject* LoadedObj = NewObject<USerializationTestObject>();
		FMemoryReader Reader(SaveData);
		Reader.SetUseUnversionedPropertySerialization(true);
		LoadedObj->Serialize(Reader);
		CHECK(LoadedObj->NativeProperty == 123);
		CHECK(LoadedObj->NativeString == TEXT("Modified"));
		FSerializationTestPartial& LoadedPartial = LoadedObj->GetPartial<FSerializationTestPartial>();
		CHECK(LoadedPartial.PartialInt == 456);
		CHECK(LoadedPartial.PartialString == TEXT("ModifiedPartial"));
		CHECK(LoadedPartial.PartialArray.Num() == 4);
		CHECK(LoadedPartial.PartialArray[0] == 10);
		CHECK(LoadedPartial.PartialArray[3] == 40);
		CHECK(LoadedPartial.PartialOptional.IsSet());
		CHECK(LoadedPartial.PartialOptional.GetValue() == 777);
	}

	SECTION("Default values work correctly for partial properties")
	{
		USerializationTestObject* DefaultObj = NewObject<USerializationTestObject>();
		TArray<uint8> SaveData;
		FMemoryWriter Writer(SaveData);
		Writer.SetUseUnversionedPropertySerialization(true);
		DefaultObj->Serialize(Writer);
		USerializationTestObject* LoadedObj = NewObject<USerializationTestObject>();
		FMemoryReader Reader(SaveData);
		Reader.SetUseUnversionedPropertySerialization(true);
		LoadedObj->Serialize(Reader);
		FSerializationTestPartial& LoadedPartial = LoadedObj->GetPartial<FSerializationTestPartial>();
		CHECK(LoadedPartial.PartialInt == 42);
		CHECK(LoadedPartial.PartialString == TEXT("Partial"));
	}

	SECTION("Static arrays in partials serialize correctly")
	{
		USerializationTestObject* Obj = NewObject<USerializationTestObject>();
		FSerializationTestPartial& Partial2 = Obj->GetPartial<FSerializationTestPartial>();
		Partial2.PartialStaticArray[0] = 100;
		Partial2.PartialStaticArray[1] = 200;
		Partial2.PartialStaticArray[2] = 300;
		TArray<uint8> SaveData;
		FMemoryWriter Writer(SaveData);
		Writer.SetUseUnversionedPropertySerialization(true);
		Obj->Serialize(Writer);
		USerializationTestObject* LoadedObj = NewObject<USerializationTestObject>();
		FMemoryReader Reader(SaveData);
		Reader.SetUseUnversionedPropertySerialization(true);
		LoadedObj->Serialize(Reader);
		FSerializationTestPartial& LoadedPartial = LoadedObj->GetPartial<FSerializationTestPartial>();
		CHECK(LoadedPartial.PartialStaticArray[0] == 100);
		CHECK(LoadedPartial.PartialStaticArray[1] == 200);
		CHECK(LoadedPartial.PartialStaticArray[2] == 300);
	}
}

TEST_CASE("Partials InheritedPartialProperties", "[CoreUObject][Serialization][Partials]")
{
	if (!CanUseUnversionedPropertySerialization(nullptr))
	{
		SKIP("This target has unversioned property serialization off.");
	}

	SECTION("Derived class serializes both base and derived partial properties")
	{
		UDerivedSerializationTestObject* OriginalObj = NewObject<UDerivedSerializationTestObject>();
		FSerializationTestPartial& BasePartial = OriginalObj->GetPartial<FSerializationTestPartial>();
		BasePartial.PartialInt = 111;
		FDerivedSerializationTestPartial& DerivedPartial = OriginalObj->GetPartial<FDerivedSerializationTestPartial>();
		DerivedPartial.DerivedPartialFloat = 2.71f;
		TArray<uint8> SaveData;
		FMemoryWriter Writer(SaveData);
		Writer.SetUseUnversionedPropertySerialization(true);
		OriginalObj->Serialize(Writer);
		UDerivedSerializationTestObject* LoadedObj = NewObject<UDerivedSerializationTestObject>();
		FMemoryReader Reader(SaveData);
		Reader.SetUseUnversionedPropertySerialization(true);
		LoadedObj->Serialize(Reader);
		FSerializationTestPartial& LoadedBasePartial = LoadedObj->GetPartial<FSerializationTestPartial>();
		CHECK(LoadedBasePartial.PartialInt == 111);
		FDerivedSerializationTestPartial& LoadedDerivedPartial = LoadedObj->GetPartial<FDerivedSerializationTestPartial>();
		CHECK(LoadedDerivedPartial.DerivedPartialFloat == 2.71f);
	}
}

TEST_CASE("Partials GetDefaultValue_NegativeOffset", "[CoreUObject][Serialization][Partials]")
{
	if (!CanUseUnversionedPropertySerialization(nullptr))
	{
		SKIP("This target has unversioned property serialization off.");
	}

	USerializationTestObject* Obj = NewObject<USerializationTestObject>();
	FSerializationTestPartial& Partial = Obj->GetPartial<FSerializationTestPartial>();
	Partial.PartialString = TEXT("ModifiedValue");
	TArray<uint8> SaveData;
	FMemoryWriter Writer(SaveData);
	Writer.SetUseUnversionedPropertySerialization(true);
	FStructuredArchiveFromArchive Adapter(Writer);
	UClass* Class = Obj->GetClass();
	const void* Defaults = Class->GetDefaultObject();
	Class->SerializeTaggedProperties(Adapter.GetSlot(), (uint8*)Obj, Class, (uint8*)Defaults);
	CHECK(SaveData.Num() > 0);
}

// ============================================================================
// Non-public members - the generated statics are a friend of the partial
// ============================================================================

TEST_CASE("Partials NonPublicMembers", "[CoreUObject][Partials][UHT]")
{
	UTestPartialObject* TestObj = NewObject<UTestPartialObject>();
	UClass* TestClass = TestObj->GetClass();
	FTestAccessPartial& Partial = TestObj->GetPartial<FTestAccessPartial>();

	SECTION("Private partial constructor runs")
	{
		CHECK(Partial.GetProtectedValue() == 7);
		CHECK(Partial.GetPrivateValue() == 11);
		CHECK(Partial.GetPrivateString() == TEXT("Private"));
		CHECK(Partial.GetPrivateBitfield());
	}

	SECTION("Private partial constructor runs for the CDO")
	{
		UTestPartialObject* CDO = GetMutableDefault<UTestPartialObject>();
		FTestAccessPartial& CDOPartial = CDO->GetPartial<FTestAccessPartial>();
		CHECK(CDOPartial.GetProtectedValue() == 7);
		CHECK(CDOPartial.GetPrivateValue() == 11);
		CHECK(CDOPartial.GetPrivateBitfield());
	}

	SECTION("Non-public partial properties are on the owner class with their access flags")
	{
		FProperty* ProtectedProp = TestClass->FindPropertyByName(FName("ProtectedValue"));
		FProperty* PrivateProp = TestClass->FindPropertyByName(FName("PrivateValue"));
		REQUIRE(ProtectedProp != nullptr);
		REQUIRE(PrivateProp != nullptr);
		CHECK(ProtectedProp->GetOwnerClass() == TestClass);
		CHECK(ProtectedProp->HasAllPropertyFlags(CPF_Edit | CPF_DisableEditOnInstance));
		CHECK(ProtectedProp->HasAnyPropertyFlags(CPF_NativeAccessSpecifierProtected));
		CHECK(PrivateProp->HasAnyPropertyFlags(CPF_NativeAccessSpecifierPrivate));
	}

	SECTION("Reflected access to non-public partial properties reaches the partial's members")
	{
		FIntProperty* PrivateProp = CastField<FIntProperty>(TestClass->FindPropertyByName(FName("PrivateValue")));
		REQUIRE(PrivateProp != nullptr);
		CHECK(PrivateProp->GetPropertyValue_InContainer(TestObj) == 11);
		PrivateProp->SetPropertyValue_InContainer(TestObj, 21);
		CHECK(Partial.GetPrivateValue() == 21);

		FStrProperty* StringProp = CastField<FStrProperty>(TestClass->FindPropertyByName(FName("PrivateString")));
		REQUIRE(StringProp != nullptr);
		CHECK(StringProp->GetPropertyValue_InContainer(TestObj) == TEXT("Private"));
		StringProp->SetPropertyValue_InContainer(TestObj, TEXT("Reflected"));
		CHECK(Partial.GetPrivateString() == TEXT("Reflected"));

		FArrayProperty* ArrayProp = CastField<FArrayProperty>(TestClass->FindPropertyByName(FName("ProtectedArray")));
		REQUIRE(ArrayProp != nullptr);
		FScriptArrayHelper ArrayHelper(ArrayProp, ArrayProp->ContainerPtrToValuePtr<void>(TestObj));
		CHECK(ArrayHelper.Num() == 2);
	}

	SECTION("Non-public partial UFUNCTIONs are on the owner class and callable through reflection")
	{
		UFunction* AddFunc = TestClass->FindFunctionByName(FName("AddToProtectedValue"));
		REQUIRE(AddFunc != nullptr);
		CHECK(AddFunc->GetOuter() == TestClass);
		struct { int32 Value; int32 ReturnValue; } AddParams{ 5, 0 };
		TestObj->ProcessEvent(AddFunc, &AddParams);
		CHECK(AddParams.ReturnValue == 12);

		UFunction* SetFunc = TestClass->FindFunctionByName(FName("SetPrivateValue"));
		REQUIRE(SetFunc != nullptr);
		struct { int32 NewValue; } SetParams{ 33 };
		TestObj->ProcessEvent(SetFunc, &SetParams);
		CHECK(Partial.GetPrivateValue() == 33);

		UFunction* GetFunc = TestClass->FindFunctionByName(FName("GetPrivateValueBP"));
		REQUIRE(GetFunc != nullptr);
		CHECK(GetFunc->HasAllFunctionFlags(FUNC_BlueprintCallable | FUNC_BlueprintPure));
		struct { int32 ReturnValue; } GetParams{ 0 };
		TestObj->ProcessEvent(GetFunc, &GetParams);
		CHECK(GetParams.ReturnValue == 33);
	}

	SECTION("Private partial BeginDestroy and destructor run when GC destroys the owner")
	{
		TestObj->AddToRoot();
		CollectGarbage(RF_NoFlags);

		const int32 BeginDestroyCountBefore = FTestAccessPartial::GetBeginDestroyCount();
		const int32 DestructCountBefore = FTestAccessPartial::GetDestructCount();
		TWeakObjectPtr<UTestPartialObject> Weak = NewObject<UTestPartialObject>();
		CollectGarbage(RF_NoFlags);
		TestObj->RemoveFromRoot();

		CHECK(!Weak.IsValid());
		CHECK(FTestAccessPartial::GetBeginDestroyCount() == BeginDestroyCountBefore + 1);
		CHECK(FTestAccessPartial::GetDestructCount() == DestructCountBefore + 1);
	}
}

// With constinit UObjects FBoolProperty::LinkInternal computes a bitfield's offset from SetBit, which is relative to
// the struct holding the bitfield, so it must be added to the partial offset that ConstructUClassPartials put in place.
// Native bools already have their offset at compile time and must keep the partial offset as well.
TEST_CASE("Partials BitfieldBool", "[CoreUObject][Partials][UHT]")
{
	UTestPartialObject* TestObj = NewObject<UTestPartialObject>();
	FTestAccessPartial& Partial = TestObj->GetPartial<FTestAccessPartial>();

	FBoolProperty* BitProp = CastField<FBoolProperty>(TestObj->GetClass()->FindPropertyByName(FName("bPrivateBitfield")));
	REQUIRE(BitProp != nullptr);
	CHECK(!BitProp->IsNativeBool());
	CHECK(BitProp->GetPropertyValue_InContainer(TestObj));
	BitProp->SetPropertyValue_InContainer(TestObj, false);
	CHECK(!Partial.GetPrivateBitfield());
	CHECK(Partial.GetPrivateValue() == 11);
	BitProp->SetPropertyValue_InContainer(TestObj, true);
	CHECK(Partial.GetPrivateBitfield());

	FSecondObjectPartial& SecondPartial = TestObj->GetPartial<FSecondObjectPartial>();
	FBoolProperty* NativeBoolProp = CastField<FBoolProperty>(TestObj->GetClass()->FindPropertyByName(FName("bPartialBool")));
	REQUIRE(NativeBoolProp != nullptr);
	CHECK(NativeBoolProp->IsNativeBool());
	CHECK(NativeBoolProp->ContainerPtrToValuePtr<void>(TestObj) == &SecondPartial.bPartialBool);
	CHECK(NativeBoolProp->GetPropertyValue_InContainer(TestObj));
	NativeBoolProp->SetPropertyValue_InContainer(TestObj, false);
	CHECK(!SecondPartial.bPartialBool);
	CHECK(SecondPartial.PartialFloat == 3.14f);
	NativeBoolProp->SetPropertyValue_InContainer(TestObj, true);
	CHECK(SecondPartial.bPartialBool);
}

namespace UE::PartialTests::Private
{
	struct FNativeBool
	{
		const TCHAR* Name;
		TFunction<bool()> Get;
		bool bInitial;
	};

	// Flips every bool property of the object through reflection, one at a time, and checks that exactly the matching native member changed
	void CheckBoolProperties(UObject* Obj, const TArray<FNativeBool>& NativeBools, TFunctionRef<void()> CheckOtherValues)
	{
		int32 NumBoolProperties = 0;
		for (TFieldIterator<FBoolProperty> It(Obj->GetClass()); It; ++It)
		{
			++NumBoolProperties;
		}
		CHECK(NumBoolProperties == NativeBools.Num());

		for (const FNativeBool& Flipped : NativeBools)
		{
			INFO("Flipping " << FString(Flipped.Name));
			FBoolProperty* Prop = CastField<FBoolProperty>(Obj->GetClass()->FindPropertyByName(FName(Flipped.Name)));
			REQUIRE(Prop != nullptr);
			CHECK(Prop->GetPropertyValue_InContainer(Obj) == Flipped.bInitial);

			Prop->SetPropertyValue_InContainer(Obj, !Flipped.bInitial);
			for (const FNativeBool& Other : NativeBools)
			{
				INFO("Reading " << FString(Other.Name));
				const bool bExpected = (&Other == &Flipped) ? !Other.bInitial : Other.bInitial;
				CHECK(Other.Get() == bExpected);
				FBoolProperty* OtherProp = CastField<FBoolProperty>(Obj->GetClass()->FindPropertyByName(FName(Other.Name)));
				REQUIRE(OtherProp != nullptr);
				CHECK(OtherProp->GetPropertyValue_InContainer(Obj) == bExpected);
			}
			CheckOtherValues();

			Prop->SetPropertyValue_InContainer(Obj, Flipped.bInitial);
			CHECK(Flipped.Get() == Flipped.bInitial);
		}
	}
}

TEST_CASE("Partials BitfieldBool spanning bytes", "[CoreUObject][Partials][UHT]")
{
	using namespace UE::PartialTests::Private;

	UDerivedBitfieldPartialObject* Obj = NewObject<UDerivedBitfieldPartialObject>();
	FBitfieldPartial& Partial = Obj->GetPartial<FBitfieldPartial>();
	FBitfieldOtherPartial& Other = Obj->GetPartial<FBitfieldOtherPartial>();
	FDerivedBitfieldPartial& Derived = Obj->GetPartial<FDerivedBitfieldPartial>();

	TArray<FNativeBool> NativeBools =
	{
		{ TEXT("bOwnerBitA"), [Obj] { return !!Obj->bOwnerBitA; }, true },
		{ TEXT("bOwnerBitB"), [Obj] { return !!Obj->bOwnerBitB; }, false },
		{ TEXT("bDerivedOwnerBit"), [Obj] { return !!Obj->bDerivedOwnerBit; }, false },
		{ TEXT("bBit0"), [&Partial] { return !!Partial.bBit0; }, true },
		{ TEXT("bBit1"), [&Partial] { return !!Partial.bBit1; }, false },
		{ TEXT("bBit2"), [&Partial] { return !!Partial.bBit2; }, true },
		{ TEXT("bBit3"), [&Partial] { return !!Partial.bBit3; }, false },
		{ TEXT("bBit4"), [&Partial] { return !!Partial.bBit4; }, true },
		{ TEXT("bBit5"), [&Partial] { return !!Partial.bBit5; }, false },
		{ TEXT("bBit6"), [&Partial] { return !!Partial.bBit6; }, true },
		{ TEXT("bBit7"), [&Partial] { return !!Partial.bBit7; }, false },
		{ TEXT("bBit8"), [&Partial] { return !!Partial.bBit8; }, true },
		{ TEXT("bBit9"), [&Partial] { return !!Partial.bBit9; }, false },
		{ TEXT("bNativeBool"), [&Partial] { return Partial.bNativeBool; }, true },
		{ TEXT("bOtherNativeBool"), [&Other] { return Other.bOtherNativeBool; }, false },
		{ TEXT("bOtherBit"), [&Other] { return !!Other.bOtherBit; }, true },
		{ TEXT("bDerivedBit"), [&Derived] { return !!Derived.bDerivedBit; }, true },
		{ TEXT("bDerivedNativeBool"), [&Derived] { return Derived.bDerivedNativeBool; }, true },
	};

	SECTION("Bool properties point into the partial that holds them")
	{
		auto ValuePtr = [Obj](const TCHAR* Name) -> const void*
		{
			FProperty* Prop = Obj->GetClass()->FindPropertyByName(FName(Name));
			return Prop ? Prop->ContainerPtrToValuePtr<void>(Obj) : nullptr;
		};
		auto IsInside = [](const void* Ptr, const void* Start, SIZE_T Size)
		{
			return (const uint8*)Ptr >= (const uint8*)Start && (const uint8*)Ptr < (const uint8*)Start + Size;
		};

		CHECK(ValuePtr(TEXT("bNativeBool")) == &Partial.bNativeBool);
		CHECK(ValuePtr(TEXT("bOtherNativeBool")) == &Other.bOtherNativeBool);
		CHECK(ValuePtr(TEXT("bDerivedNativeBool")) == &Derived.bDerivedNativeBool);
		for (const TCHAR* Name : { TEXT("bBit0"), TEXT("bBit7"), TEXT("bBit8"), TEXT("bBit9") })
		{
			INFO(FString(Name));
			CHECK(IsInside(ValuePtr(Name), &Partial, sizeof(FBitfieldPartial)));
		}
		CHECK(IsInside(ValuePtr(TEXT("bOtherBit")), &Other, sizeof(FBitfieldOtherPartial)));
		CHECK(IsInside(ValuePtr(TEXT("bDerivedBit")), &Derived, sizeof(FDerivedBitfieldPartial)));
		CHECK(IsInside(ValuePtr(TEXT("bOwnerBitA")), Obj, sizeof(UDerivedBitfieldPartialObject)));
		CHECK(IsInside(ValuePtr(TEXT("bDerivedOwnerBit")), Obj, sizeof(UDerivedBitfieldPartialObject)));
		CHECK(ValuePtr(TEXT("bBit0")) != ValuePtr(TEXT("bBit8")));
	}

	SECTION("Each bool property changes only its own native member")
	{
		CheckBoolProperties(Obj, NativeBools, [Obj, &Partial]
		{
			CHECK(Obj->OwnerValue == 21);
			CHECK(Partial.ValueBefore == 31);
			CHECK(Partial.ValueAfter == 32);
		});
	}

	SECTION("Base class without the derived partial")
	{
		UBitfieldPartialObject* BaseObj = NewObject<UBitfieldPartialObject>();
		FBitfieldPartial& BasePartial = BaseObj->GetPartial<FBitfieldPartial>();
		FBitfieldOtherPartial& BaseOther = BaseObj->GetPartial<FBitfieldOtherPartial>();

		TArray<FNativeBool> BaseBools =
		{
			{ TEXT("bOwnerBitA"), [BaseObj] { return !!BaseObj->bOwnerBitA; }, true },
			{ TEXT("bOwnerBitB"), [BaseObj] { return !!BaseObj->bOwnerBitB; }, false },
			{ TEXT("bBit0"), [&BasePartial] { return !!BasePartial.bBit0; }, true },
			{ TEXT("bBit1"), [&BasePartial] { return !!BasePartial.bBit1; }, false },
			{ TEXT("bBit2"), [&BasePartial] { return !!BasePartial.bBit2; }, true },
			{ TEXT("bBit3"), [&BasePartial] { return !!BasePartial.bBit3; }, false },
			{ TEXT("bBit4"), [&BasePartial] { return !!BasePartial.bBit4; }, true },
			{ TEXT("bBit5"), [&BasePartial] { return !!BasePartial.bBit5; }, false },
			{ TEXT("bBit6"), [&BasePartial] { return !!BasePartial.bBit6; }, true },
			{ TEXT("bBit7"), [&BasePartial] { return !!BasePartial.bBit7; }, false },
			{ TEXT("bBit8"), [&BasePartial] { return !!BasePartial.bBit8; }, true },
			{ TEXT("bBit9"), [&BasePartial] { return !!BasePartial.bBit9; }, false },
			{ TEXT("bNativeBool"), [&BasePartial] { return BasePartial.bNativeBool; }, true },
			{ TEXT("bOtherNativeBool"), [&BaseOther] { return BaseOther.bOtherNativeBool; }, false },
			{ TEXT("bOtherBit"), [&BaseOther] { return !!BaseOther.bOtherBit; }, true },
		};
		CheckBoolProperties(BaseObj, BaseBools, [BaseObj, &BasePartial]
		{
			CHECK(BaseObj->OwnerValue == 21);
			CHECK(BasePartial.ValueBefore == 31);
			CHECK(BasePartial.ValueAfter == 32);
		});
	}
}

// ============================================================================
// Moving a property from a class into a partial - tagged data saved before the move must still load
// ============================================================================

namespace UE::PartialTests
{
	static void SaveTagged(UObject* Obj, TArray<uint8>& OutData)
	{
		FMemoryWriter Writer(OutData);
		FObjectAndNameAsStringProxyArchive Ar(Writer, false);
		FStructuredArchiveFromArchive Adapter(Ar);
		UClass* Class = Obj->GetClass();
		Class->SerializeTaggedProperties(Adapter.GetSlot(), (uint8*)Obj, Class, (uint8*)Class->GetDefaultObject());
	}

	static void LoadTagged(UObject* Obj, const TArray<uint8>& Data)
	{
		FMemoryReader Reader(Data);
		FObjectAndNameAsStringProxyArchive Ar(Reader, false);
		FStructuredArchiveFromArchive Adapter(Ar);
		UClass* Class = Obj->GetClass();
		Class->SerializeTaggedProperties(Adapter.GetSlot(), (uint8*)Obj, Class, (uint8*)Class->GetDefaultObject());
	}
}

TEST_CASE("Partials MovedPropertyTaggedSerialization", "[CoreUObject][Serialization][Partials]")
{
	using namespace UE::PartialTests;

	SECTION("Tagged data saved before the move loads into the partial")
	{
		UMovedPropertyNativeObject* OldObj = NewObject<UMovedPropertyNativeObject>();
		OldObj->StayingValue = 10;
		OldObj->MovedValue = 20;
		OldObj->MovedString = TEXT("SavedBeforeMove");
		TArray<uint8> SaveData;
		SaveTagged(OldObj, SaveData);
		CHECK(SaveData.Num() > 0);

		UMovedPropertyPartialObject* NewObj = NewObject<UMovedPropertyPartialObject>();
		LoadTagged(NewObj, SaveData);
		CHECK(NewObj->StayingValue == 10);
		FMovedPropertyPartial& Partial = NewObj->GetPartial<FMovedPropertyPartial>();
		CHECK(Partial.GetMovedValue() == 20);
		CHECK(Partial.GetMovedString() == TEXT("SavedBeforeMove"));
	}

	SECTION("Tagged data saved from the partial loads into the original layout")
	{
		UMovedPropertyPartialObject* NewObj = NewObject<UMovedPropertyPartialObject>();
		NewObj->StayingValue = 30;
		FProperty* MovedValueProp = NewObj->GetClass()->FindPropertyByName(FName("MovedValue"));
		REQUIRE(MovedValueProp != nullptr);
		CastFieldChecked<FIntProperty>(MovedValueProp)->SetPropertyValue_InContainer(NewObj, 40);
		TArray<uint8> SaveData;
		SaveTagged(NewObj, SaveData);

		UMovedPropertyNativeObject* OldObj = NewObject<UMovedPropertyNativeObject>();
		LoadTagged(OldObj, SaveData);
		CHECK(OldObj->StayingValue == 30);
		CHECK(OldObj->MovedValue == 40);
		CHECK(OldObj->MovedString == TEXT("Default"));
	}

	SECTION("Tagged data with default partial values leaves the partial at its defaults")
	{
		UMovedPropertyNativeObject* OldObj = NewObject<UMovedPropertyNativeObject>();
		OldObj->StayingValue = 50;
		TArray<uint8> SaveData;
		SaveTagged(OldObj, SaveData);

		UMovedPropertyPartialObject* NewObj = NewObject<UMovedPropertyPartialObject>();
		LoadTagged(NewObj, SaveData);
		CHECK(NewObj->StayingValue == 50);
		FMovedPropertyPartial& Partial = NewObj->GetPartial<FMovedPropertyPartial>();
		CHECK(Partial.GetMovedValue() == 2);
		CHECK(Partial.GetMovedString() == TEXT("Default"));
	}
}

// ============================================================================
// Classes created at runtime (e.g. Blueprint generated classes) deriving from a class with partials
// ============================================================================

namespace UE::PartialTests
{
	// Builds a class the way the Blueprint compiler does: only script-inherited flags (so no CLASS_Partial)
	// and one added property, without linking it
	static UClass* NewUnlinkedRuntimeSubclass(UClass* SuperClass, TFunctionRef<FProperty*(UClass*)> NewProperty)
	{
		UClass* NewClass = NewObject<UClass>(GetTransientPackage(), NAME_None, RF_Public | RF_Transient);
		NewClass->ClassFlags |= (SuperClass->ClassFlags & CLASS_ScriptInherit) | CLASS_CompiledFromBlueprint;
		NewClass->ClassCastFlags |= SuperClass->ClassCastFlags;
		NewClass->AddCppProperty(NewProperty(NewClass));
		NewClass->SetSuperStruct(SuperClass);
		NewClass->Bind();
		return NewClass;
	}

	// Same as NewUnlinkedRuntimeSubclass, then relinked so the layout is computed at runtime
	static UClass* NewRuntimeSubclass(UClass* SuperClass, TFunctionRef<FProperty*(UClass*)> NewProperty)
	{
		UClass* NewClass = NewUnlinkedRuntimeSubclass(SuperClass, NewProperty);
		NewClass->StaticLink(/*bRelinkExistingProperties =*/ true);
		NewClass->AssembleReferenceTokenStream();
		NewClass->AddToRoot();
		return NewClass;
	}

	static UClass* NewRuntimeSubclass(UClass* SuperClass, FName PropertyName)
	{
		return NewRuntimeSubclass(SuperClass, [PropertyName](UClass* Owner) -> FProperty* { return new FIntProperty(Owner, PropertyName); });
	}

	static UClass* NewRuntimeSubclass(UClass* SuperClass, FName PropertyName, UScriptStruct* Struct)
	{
		return NewRuntimeSubclass(SuperClass, [PropertyName, Struct](UClass* Owner) -> FProperty*
		{
			FStructProperty* Property = new FStructProperty(Owner, PropertyName);
			Property->Struct = Struct;
			return Property;
		});
	}
}

TEST_CASE("Partials RuntimeSubclass", "[CoreUObject][Partials]")
{
	using namespace UE::PartialTests;

	UClass* NativeClass = UTestPartialObject::StaticClass();
	UClass* RuntimeClass = NewRuntimeSubclass(NativeClass, FName("RuntimeValue"));
	UClass* RuntimeSubclass = NewRuntimeSubclass(RuntimeClass, FName("RuntimeSubValue"));
	ON_SCOPE_EXIT
	{
		RuntimeSubclass->RemoveFromRoot();
		RuntimeClass->RemoveFromRoot();
	};

	FIntProperty* RuntimeProp = CastField<FIntProperty>(RuntimeSubclass->FindPropertyByName(FName("RuntimeValue")));
	FIntProperty* RuntimeSubProp = CastField<FIntProperty>(RuntimeSubclass->FindPropertyByName(FName("RuntimeSubValue")));
	REQUIRE(RuntimeProp != nullptr);
	REQUIRE(RuntimeSubProp != nullptr);

	SECTION("Runtime subclasses keep the partial memory in front of the object")
	{
		CHECK(NativeClass->GetPropertiesStartOffset() < 0);
		CHECK(RuntimeClass->GetPropertiesStartOffset() == NativeClass->GetPropertiesStartOffset());
		CHECK(RuntimeSubclass->GetPropertiesStartOffset() == NativeClass->GetPropertiesStartOffset());
		CHECK(RuntimeClass->GetMinAlignment() == NativeClass->GetMinAlignment());
	}

	SECTION("Properties added by runtime subclasses start after the super class object and fit in the allocation")
	{
		const int32 NativeObjectEnd = NativeClass->GetPropertiesSize() + NativeClass->GetPropertiesStartOffset();
		const int32 RuntimeObjectEnd = RuntimeClass->GetPropertiesSize() + RuntimeClass->GetPropertiesStartOffset();
		const int32 RuntimeSubObjectEnd = RuntimeSubclass->GetPropertiesSize() + RuntimeSubclass->GetPropertiesStartOffset();
		CHECK(RuntimeProp->GetOffset_ForInternal() >= NativeObjectEnd);
		CHECK(RuntimeProp->GetOffset_ForInternal() + RuntimeProp->GetSize() <= RuntimeObjectEnd);
		CHECK(RuntimeSubProp->GetOffset_ForInternal() >= RuntimeObjectEnd);
		CHECK(RuntimeSubProp->GetOffset_ForInternal() + RuntimeSubProp->GetSize() <= RuntimeSubObjectEnd);
	}

	SECTION("Partials are constructed for instances and the CDO of runtime subclasses")
	{
		UTestPartialObject* Obj = CastChecked<UTestPartialObject>(NewObject<UObject>(GetTransientPackage(), RuntimeSubclass));
		CHECK(Obj->NativeValue == 100);
		FTestObjectPartial& Partial = Obj->GetPartial<FTestObjectPartial>();
		CHECK(Partial.PartialValue == 43);
		CHECK(Partial.PartialString == TEXT("PartialDefault"));
		CHECK(Partial.PartialArray.Num() == 3);
		CHECK(Obj->GetPartial<FTestAccessPartial>().GetPrivateValue() == 11);

		UTestPartialObject* CDO = CastChecked<UTestPartialObject>(RuntimeSubclass->GetDefaultObject());
		CHECK(CDO->GetPartial<FTestObjectPartial>().PartialString == TEXT("PartialDefault"));
		CHECK(CDO->GetPartial<FTestAccessPartial>().GetProtectedValue() == 7);
	}

	SECTION("Partial, native and runtime properties of a runtime subclass instance don't overlap")
	{
		UTestPartialObject* Obj = CastChecked<UTestPartialObject>(NewObject<UObject>(GetTransientPackage(), RuntimeSubclass));
		FIntProperty* PartialProp = CastField<FIntProperty>(RuntimeSubclass->FindPropertyByName(FName("PartialValue")));
		FIntProperty* NativeProp = CastField<FIntProperty>(RuntimeSubclass->FindPropertyByName(FName("NativeValue")));
		REQUIRE(PartialProp != nullptr);
		REQUIRE(NativeProp != nullptr);

		PartialProp->SetPropertyValue_InContainer(Obj, 1);
		NativeProp->SetPropertyValue_InContainer(Obj, 2);
		RuntimeProp->SetPropertyValue_InContainer(Obj, 3);
		RuntimeSubProp->SetPropertyValue_InContainer(Obj, 4);

		CHECK(Obj->GetPartial<FTestObjectPartial>().PartialValue == 1);
		CHECK(Obj->NativeValue == 2);
		CHECK(RuntimeProp->GetPropertyValue_InContainer(Obj) == 3);
		CHECK(RuntimeSubProp->GetPropertyValue_InContainer(Obj) == 4);
		CHECK(Obj->GetPartial<FTestObjectPartial>().PartialString == TEXT("PartialDefault"));
		CHECK(Obj->GetPartial<FTestAccessPartial>().GetPrivateValue() == 11);
	}

	SECTION("Only properties within the memory of a super class are in its container")
	{
		UClass* DerivedClass = UDerivedTestPartialObject::StaticClass();
		FProperty* PartialProp = NativeClass->FindPropertyByName(FName("PartialValue"));
		FProperty* DerivedPartialProp = DerivedClass->FindPropertyByName(FName("DerivedPartialValue"));
		REQUIRE(PartialProp != nullptr);
		REQUIRE(DerivedPartialProp != nullptr);
		REQUIRE(RuntimeProp->GetOffset_ForInternal() + RuntimeProp->GetSize() <= NativeClass->GetPropertiesSize()); // Otherwise this doesn't test anything

		CHECK(PartialProp->IsInContainer(NativeClass));
		CHECK(PartialProp->IsInContainer(RuntimeClass));
		CHECK(RuntimeProp->IsInContainer(RuntimeClass));
		CHECK(!RuntimeProp->IsInContainer(NativeClass));
		CHECK(!RuntimeSubProp->IsInContainer(RuntimeClass));

		// Partials of a derived class are allocated in front of the partials of its super class
		CHECK(DerivedPartialProp->IsInContainer(DerivedClass));
		CHECK(!DerivedPartialProp->IsInContainer(NativeClass));

		// Loading the CDO of a runtime subclass takes the defaults from the CDO of its super class
		UObject* NativeCDO = NativeClass->GetDefaultObject();
		CHECK(PartialProp->ContainerPtrToValuePtrForDefaults<uint8>(NativeClass, NativeCDO) != nullptr);
		CHECK(RuntimeProp->ContainerPtrToValuePtrForDefaults<uint8>(NativeClass, NativeCDO) == nullptr);
	}

	SECTION("Partial BeginDestroy and destructor run when GC destroys a runtime subclass instance")
	{
		CollectGarbage(RF_NoFlags);

		const int32 BeginDestroyCountBefore = FTestAccessPartial::GetBeginDestroyCount();
		const int32 DestructCountBefore = FTestAccessPartial::GetDestructCount();
		TWeakObjectPtr<UObject> Weak = NewObject<UObject>(GetTransientPackage(), RuntimeSubclass);
		CollectGarbage(RF_NoFlags);

		CHECK(!Weak.IsValid());
		CHECK(FTestAccessPartial::GetBeginDestroyCount() == BeginDestroyCountBefore + 1);
		CHECK(FTestAccessPartial::GetDestructCount() == DestructCountBefore + 1);
	}
}

TEST_CASE("Partials RuntimeSubclass With Stale Partial Flag", "[CoreUObject][Partials]")
{
	using namespace UE::PartialTests;

	// CLASS_Partial reuses the bit of the deprecated CLASS_NoExport, which old assets can still have set. Loading strips it, and linking
	// mustn't depend on it either
	CHECK(EnumHasAnyFlags(CLASS_ShouldNeverBeLoaded, CLASS_Partial));

	UClass* NativeClass = UTestPartialObject::StaticClass();
	UClass* RuntimeClass = NewUnlinkedRuntimeSubclass(NativeClass, [](UClass* Owner) -> FProperty* { return new FIntProperty(Owner, FName("RuntimeValue")); });
	RuntimeClass->ClassFlags |= CLASS_Partial;
	RuntimeClass->AddToRoot();
	ON_SCOPE_EXIT
	{
		RuntimeClass->RemoveFromRoot();
	};
	RuntimeClass->StaticLink(/*bRelinkExistingProperties =*/ true);

	REQUIRE(NativeClass->GetPropertiesStartOffset() < 0);
	REQUIRE(RuntimeClass->GetPropertiesStartOffset() == NativeClass->GetPropertiesStartOffset());

	FIntProperty* RuntimeProp = CastField<FIntProperty>(RuntimeClass->FindPropertyByName(FName("RuntimeValue")));
	REQUIRE(RuntimeProp != nullptr);
	CHECK(RuntimeProp->GetOffset_ForInternal() >= NativeClass->GetPropertiesSize() + NativeClass->GetPropertiesStartOffset());
	CHECK(RuntimeProp->GetOffset_ForInternal() + RuntimeProp->GetSize() <= RuntimeClass->GetPropertiesSize() + RuntimeClass->GetPropertiesStartOffset());

	// A start offset after the one of the super class puts the super class schema at a negative offset, which hit a check in the schema packer
	RuntimeClass->AssembleReferenceTokenStream();

	UTestPartialObject* Obj = CastChecked<UTestPartialObject>(NewObject<UObject>(GetTransientPackage(), RuntimeClass));
	RuntimeProp->SetPropertyValue_InContainer(Obj, 4);
	CHECK(Obj->GetPartial<FTestObjectPartial>().PartialValue == 43);
	CHECK(Obj->GetPartial<FTestObjectPartial>().PartialString == TEXT("PartialDefault"));
	CHECK(RuntimeProp->GetPropertyValue_InContainer(Obj) == 4);
}

TEST_CASE("Partials RuntimeSubclass Alignment", "[CoreUObject][Partials]")
{
	using namespace UE::PartialTests;

	UClass* NativeClass = UTestPartialObject::StaticClass();
	UScriptStruct* AlignedStruct = TBaseStructure<FTransform>::Get();
	const int32 StructAlignment = AlignedStruct->GetMinAlignment();
	REQUIRE(StructAlignment > NativeClass->GetMinAlignment()); // Otherwise this doesn't test anything

	UClass* AlignedClass = NewRuntimeSubclass(NativeClass, FName("AlignedValue"), AlignedStruct);
	UClass* AlignedSubclass = NewRuntimeSubclass(AlignedClass, FName("AlignedSubValue"));
	ON_SCOPE_EXIT
	{
		AlignedSubclass->RemoveFromRoot();
		AlignedClass->RemoveFromRoot();
	};

	FStructProperty* AlignedProp = CastField<FStructProperty>(AlignedSubclass->FindPropertyByName(FName("AlignedValue")));
	FIntProperty* AlignedSubProp = CastField<FIntProperty>(AlignedSubclass->FindPropertyByName(FName("AlignedSubValue")));
	REQUIRE(AlignedProp != nullptr);
	REQUIRE(AlignedSubProp != nullptr);

	SECTION("A property with higher alignment pads in front of the partial memory")
	{
		CHECK(AlignedClass->GetMinAlignment() == StructAlignment);
		CHECK(AlignedClass->GetPropertiesStartOffset() <= NativeClass->GetPropertiesStartOffset());
		CHECK((-AlignedClass->GetPropertiesStartOffset()) % StructAlignment == 0);
		CHECK(AlignedProp->GetOffset_ForInternal() % StructAlignment == 0);
		CHECK(AlignedSubclass->GetPropertiesStartOffset() == AlignedClass->GetPropertiesStartOffset());
		CHECK(AlignedSubProp->GetOffset_ForInternal() >= AlignedProp->GetOffset_ForInternal() + AlignedProp->GetSize());
	}

	SECTION("Instances keep the object, partials and aligned properties aligned")
	{
		UTestPartialObject* Obj = CastChecked<UTestPartialObject>(NewObject<UObject>(GetTransientPackage(), AlignedSubclass));
		CHECK(((UPTRINT)Obj % StructAlignment) == 0);
		CHECK(((UPTRINT)AlignedProp->ContainerPtrToValuePtr<void>(Obj) % StructAlignment) == 0);
		CHECK(((UPTRINT)&Obj->GetPartial<FTestObjectPartial>() % alignof(FTestObjectPartial)) == 0);

		FTransform* Transform = AlignedProp->ContainerPtrToValuePtr<FTransform>(Obj);
		CHECK(Transform->Equals(FTransform::Identity)); // Constructed, not copied from past the end of the native CDO
		CHECK(AlignedProp->ContainerPtrToValuePtr<FTransform>(AlignedSubclass->GetDefaultObject())->Equals(FTransform::Identity));
		Transform->SetTranslation(FVector(1.0, 2.0, 3.0));
		AlignedSubProp->SetPropertyValue_InContainer(Obj, 5);

		CHECK(Obj->NativeValue == 100);
		CHECK(Obj->GetPartial<FTestObjectPartial>().PartialValue == 43);
		CHECK(Obj->GetPartial<FTestObjectPartial>().PartialString == TEXT("PartialDefault"));
		CHECK(Obj->GetPartial<FTestAccessPartial>().GetPrivateValue() == 11);
		CHECK(AlignedProp->ContainerPtrToValuePtr<FTransform>(Obj)->GetTranslation() == FVector(1.0, 2.0, 3.0));
		CHECK(AlignedSubProp->GetPropertyValue_InContainer(Obj) == 5);
	}

	SECTION("Partial BeginDestroy and destructor run when GC destroys an instance with padding")
	{
		CollectGarbage(RF_NoFlags);

		const int32 BeginDestroyCountBefore = FTestAccessPartial::GetBeginDestroyCount();
		const int32 DestructCountBefore = FTestAccessPartial::GetDestructCount();
		TWeakObjectPtr<UObject> Weak = NewObject<UObject>(GetTransientPackage(), AlignedSubclass);
		CollectGarbage(RF_NoFlags);

		CHECK(!Weak.IsValid());
		CHECK(FTestAccessPartial::GetBeginDestroyCount() == BeginDestroyCountBefore + 1);
		CHECK(FTestAccessPartial::GetDestructCount() == DestructCountBefore + 1);
	}
}
TEST_CASE("Partials NativeOnly Reservation", "[CoreUObject][Partials]")
{
	CollectGarbage(RF_NoFlags);

	UNativeOnlyPartialObject* Obj = NewObject<UNativeOnlyPartialObject>();
	FNativeOnlyPartial& Partial = Obj->GetPartial<FNativeOnlyPartial>();

	// The partial must live in its own memory before the object, not on top of the object header
	CHECK((uint8*)&Partial + sizeof(FNativeOnlyPartial) <= (uint8*)Obj);
	CHECK(&Partial.GetOwner() == Obj);
	CHECK(Partial.NativeA == 0x1111);
	CHECK(Partial.NativeB == 0x2222);

	Partial.NativeA = -1;
	Partial.NativeB = -1;
	CHECK(Obj->GetClass() == UNativeOnlyPartialObject::StaticClass());
	CHECK(Obj->IsValidLowLevel());
	CHECK(Obj->OwnerValue == 3);

	CollectGarbage(RF_NoFlags);
}

TEST_CASE("Partials OverAligned", "[CoreUObject][Partials]")
{
	UClass* BaseClass = UAlignmentBasePartialObject::StaticClass();
	UClass* DerivedClass = UAlignmentDerivedPartialObject::StaticClass();
	UClass* MoreDerivedClass = UAlignmentMoreDerivedPartialObject::StaticClass();
	const int32 PartialAlignment = (int32)alignof(FOverAlignedPartial);
	REQUIRE(PartialAlignment > BaseClass->GetMinAlignment()); // Otherwise this doesn't test anything
	REQUIRE(sizeof(FAlignmentMoreDerivedPartial) % PartialAlignment != 0);

	SECTION("The partial block of the derived class starts aligned to its partials, so they're placed in front of the base class's partials")
	{
		UAlignmentDerivedPartialObject* Obj = NewObject<UAlignmentDerivedPartialObject>();
		FAlignmentBasePartial& BasePartial = Obj->GetPartial<FAlignmentBasePartial>();
		FOverAlignedPartial& AlignedPartial = Obj->GetPartial<FOverAlignedPartial>();

		CHECK(DerivedClass->GetMinAlignment() >= PartialAlignment);
		CHECK((-DerivedClass->GetPropertiesStartOffset()) % PartialAlignment == 0);
		CHECK(DerivedClass->GetPropertiesStartOffset() <= BaseClass->GetPropertiesStartOffset() - (int32)sizeof(FOverAlignedPartial));
		CHECK(((UPTRINT)Obj - (UPTRINT)&AlignedPartial) % PartialAlignment == 0);
		CHECK(IsAligned(&AlignedPartial, PartialAlignment));
		CHECK((uint8*)&AlignedPartial + sizeof(FOverAlignedPartial) <= (uint8*)&BasePartial);

		FMemory::Memset(AlignedPartial.Data, 0xff, sizeof(AlignedPartial.Data));
		CHECK(BasePartial.BaseValue == 0x1234);
		CHECK(Obj->OwnerValue == 4);
		CHECK(&AlignedPartial.GetOwner() == Obj);
		CHECK(&BasePartial.GetOwner() == Obj);
		CHECK(Obj->IsValidLowLevel());
	}

	SECTION("A subclass inherits the alignment, so a smaller partial of its own keeps the over-aligned partial aligned")
	{
		UAlignmentMoreDerivedPartialObject* Obj = NewObject<UAlignmentMoreDerivedPartialObject>();
		FOverAlignedPartial& AlignedPartial = Obj->GetPartial<FOverAlignedPartial>();
		FAlignmentMoreDerivedPartial& MoreDerivedPartial = Obj->GetPartial<FAlignmentMoreDerivedPartial>();

		CHECK(MoreDerivedClass->GetMinAlignment() >= PartialAlignment);
		CHECK((-MoreDerivedClass->GetPropertiesStartOffset()) % PartialAlignment == 0);
		CHECK(IsAligned(Obj, PartialAlignment));
		CHECK(IsAligned(&AlignedPartial, PartialAlignment));
		CHECK((uint8*)&MoreDerivedPartial + sizeof(FAlignmentMoreDerivedPartial) <= (uint8*)&AlignedPartial);

		FMemory::Memset(AlignedPartial.Data, 0xff, sizeof(AlignedPartial.Data));
		CHECK(MoreDerivedPartial.MoreDerivedValue == 0x5678);
		CHECK(Obj->GetPartial<FAlignmentBasePartial>().BaseValue == 0x1234);
		CHECK(Obj->OwnerValue == 4);
		CHECK(&MoreDerivedPartial.GetOwner() == Obj);
		CHECK(Obj->IsValidLowLevel());
	}
}

TEST_CASE("Partials Interfaces", "[CoreUObject][Partials][Interfaces]")
{
	CollectGarbage(RF_NoFlags);

	UPartialInterfaceOwnerObject* Obj = NewObject<UPartialInterfaceOwnerObject>();
	FTestInterfacePartial& Partial = Obj->GetPartial<FTestInterfacePartial>();
	CHECK(Obj->OwnerValue == 7);
	CHECK(Partial.InterfaceValue == 11);

	SECTION("ImplementsInterface")
	{
		CHECK(Obj->GetClass()->ImplementsInterface(UTestPartialCallableInterface::StaticClass()));
		CHECK(Obj->GetClass()->ImplementsInterface(UTestPartialEventInterface::StaticClass()));
		CHECK(Obj->Implements<UTestPartialCallableInterface>());
		CHECK(!UTestPartialObject::StaticClass()->ImplementsInterface(UTestPartialCallableInterface::StaticClass()));
	}
	SECTION("Cast to interface points into the partial")
	{
		ITestPartialCallableInterface* Callable = Cast<ITestPartialCallableInterface>(Obj);
		ITestPartialEventInterface* Event = Cast<ITestPartialEventInterface>(Obj);
		REQUIRE(Callable != nullptr);
		REQUIRE(Event != nullptr);
		CHECK(Callable == static_cast<ITestPartialCallableInterface*>(&Partial));
		CHECK(Event == static_cast<ITestPartialEventInterface*>(&Partial));
		CHECK(Obj->GetInterfaceAddress(UTestPartialCallableInterface::StaticClass()) == Callable);
		CHECK(Obj->GetNativeInterfaceAddress(UTestPartialEventInterface::StaticClass()) == Event);

		CHECK(Callable->GetPlainValue() == 11);
		CHECK(Callable->GetCallableValue() == 12);

		Partial.InterfaceValue = 20;
		CHECK(Callable->GetPlainValue() == 20);
	}
	SECTION("Cast from interface back to the owner")
	{
		ITestPartialCallableInterface* Callable = Cast<ITestPartialCallableInterface>(Obj);
		REQUIRE(Callable != nullptr);
		CHECK(Cast<UObject>(Callable) == Obj);
		CHECK(Cast<UPartialInterfaceOwnerObject>(Callable) == Obj);
	}
	SECTION("Execute_ on BlueprintNativeEvent")
	{
		CHECK(ITestPartialEventInterface::Execute_GetNativeEventValue(Obj) == 13);
		Partial.InterfaceValue = 30;
		CHECK(ITestPartialEventInterface::Execute_GetNativeEventValue(Obj) == 32);
	}
	SECTION("ProcessEvent on interface UFUNCTIONs")
	{
		struct FReturnParams
		{
			int32 ReturnValue = 0;
		};

		UFunction* CallableFunc = Obj->FindFunction(FName("GetCallableValue"));
		REQUIRE(CallableFunc != nullptr);
		CHECK(CallableFunc->GetOuterUClass() == UTestPartialCallableInterface::StaticClass());
		FReturnParams CallableParams;
		Obj->ProcessEvent(CallableFunc, &CallableParams);
		CHECK(CallableParams.ReturnValue == 12);

		UFunction* EventFunc = Obj->FindFunction(FName("GetNativeEventValue"));
		REQUIRE(EventFunc != nullptr);
		CHECK(EventFunc->GetOuterUClass() == UTestPartialEventInterface::StaticClass());
		FReturnParams EventParams;
		Obj->ProcessEvent(EventFunc, &EventParams);
		CHECK(EventParams.ReturnValue == 13);
	}
	SECTION("TScriptInterface")
	{
		TScriptInterface<ITestPartialCallableInterface> Script(Obj);
		CHECK(Script.GetObject() == Obj);
		CHECK(Script.GetInterface() == static_cast<ITestPartialCallableInterface*>(&Partial));
		CHECK(Script->GetCallableValue() == 12);

		TScriptInterface<ITestPartialEventInterface> EventScript = Obj;
		CHECK(EventScript.GetInterface() == static_cast<ITestPartialEventInterface*>(&Partial));
		CHECK(ITestPartialEventInterface::Execute_GetNativeEventValue(EventScript.GetObject()) == 13);
	}
	SECTION("Subclass inherits the interfaces of the base class partial")
	{
		UDerivedPartialInterfaceOwnerObject* Derived = NewObject<UDerivedPartialInterfaceOwnerObject>();
		FTestInterfacePartial& DerivedPartial = Derived->GetPartial<FTestInterfacePartial>();
		CHECK(Derived->Implements<UTestPartialCallableInterface>());
		CHECK(Cast<ITestPartialCallableInterface>(Derived) == static_cast<ITestPartialCallableInterface*>(&DerivedPartial));
		CHECK(Cast<ITestPartialEventInterface>(Derived) == static_cast<ITestPartialEventInterface*>(&DerivedPartial));
		CHECK(ITestPartialEventInterface::Execute_GetNativeEventValue(Derived) == 13);

		struct FReturnParams
		{
			int32 ReturnValue = 0;
		};
		UFunction* CallableFunc = Derived->FindFunction(FName("GetCallableValue"));
		REQUIRE(CallableFunc != nullptr);
		FReturnParams Params;
		Derived->ProcessEvent(CallableFunc, &Params);
		CHECK(Params.ReturnValue == 12);
	}

	CollectGarbage(RF_NoFlags);
}

TEST_CASE("Partials Overrides", "[CoreUObject][Partials][Interfaces]")
{
	CollectGarbage(RF_NoFlags);

	struct FReturnParams
	{
		int32 ReturnValue = 0;
	};
	auto CallUFunction = [](UObject* Obj, const TCHAR* Name)
	{
		UFunction* Func = Obj->FindFunction(FName(Name));
		REQUIRE(Func != nullptr);
		FReturnParams Params;
		Obj->ProcessEvent(Func, &Params);
		return Params.ReturnValue;
	};

	UOverridablePartialObject* BaseObj = NewObject<UOverridablePartialObject>();
	UOverridingPartialObject* DerivedObj = NewObject<UOverridingPartialObject>();
	UInheritedOverridePartialObject* InheritedObj = NewObject<UInheritedOverridePartialObject>();
	UMoreDerivedOverridingPartialObject* MoreDerivedObj = NewObject<UMoreDerivedOverridingPartialObject>();

	SECTION("Base class objects construct the base partial")
	{
		FOverridablePartial& Partial = BaseObj->GetPartial<FOverridablePartial>();
		CHECK(Partial.GetKind() == 1);
		CHECK(Partial.PartialValue == 10);
		CHECK(Cast<ITestPartialCallableInterface>(BaseObj)->GetCallableValue() == 11);
		CHECK(ITestPartialEventInterface::Execute_GetNativeEventValue(BaseObj) == 12);
		CHECK(CallUFunction(BaseObj, TEXT("GetKindUFunction")) == 1);
		CHECK(BaseObj->FindFunction(FName("GetOverridingValue")) == nullptr);
	}
	SECTION("Subclass objects construct the override in place of the base partial")
	{
		FOverridingPartial& Partial = DerivedObj->GetPartial<FOverridingPartial>();
		CHECK(&DerivedObj->GetPartial<FOverridablePartial>() == &Partial);
		CHECK(Partial.GetKind() == 2);
		CHECK(DerivedObj->GetPartial<FOverridablePartial>().GetKind() == 2);
		CHECK(&Partial.GetOwner() == DerivedObj);
		CHECK(Partial.PartialValue == 10);
		CHECK(Partial.GetPlainValue() == 210);

		DerivedObj->DerivedOwnerValue = 300;
		CHECK(Partial.GetPlainValue() == 310);
	}
	SECTION("Base class partial properties stay reachable through reflection")
	{
		FIntProperty* Prop = FindFProperty<FIntProperty>(UOverridingPartialObject::StaticClass(), TEXT("PartialValue"));
		REQUIRE(Prop != nullptr);
		CHECK(Prop->ContainerPtrToValuePtr<int32>(DerivedObj) == &DerivedObj->GetPartial<FOverridingPartial>().PartialValue);
		Prop->SetPropertyValue_InContainer(DerivedObj, 20);
		CHECK(DerivedObj->GetPartial<FOverridingPartial>().GetPlainValue() == 220);
	}
	SECTION("Regular partials of the subclass don't overlap the override")
	{
		const uint8* OverrideBegin = (const uint8*)&DerivedObj->GetPartial<FOverridingPartial>();
		const uint8* OverrideEnd = OverrideBegin + sizeof(FOverridingPartial);
		const uint8* Extra = (const uint8*)&DerivedObj->GetPartial<FOverridingObjectExtraPartial>();
		CHECK((Extra + sizeof(FOverridingObjectExtraPartial) <= OverrideBegin || Extra >= OverrideEnd));
		CHECK(Extra < (const uint8*)DerivedObj);
		CHECK(DerivedObj->GetPartial<FOverridingObjectExtraPartial>().ExtraValue == 55);
		CHECK(DerivedObj->DerivedOwnerValue == 200);
		CHECK(DerivedObj->BaseOwnerValue == 100);
	}
	SECTION("Interfaces dispatch to the override")
	{
		FOverridingPartial& Partial = DerivedObj->GetPartial<FOverridingPartial>();
		ITestPartialCallableInterface* Callable = Cast<ITestPartialCallableInterface>(DerivedObj);
		REQUIRE(Callable != nullptr);
		CHECK(Callable == static_cast<ITestPartialCallableInterface*>(&Partial));
		CHECK(Callable->GetPlainValue() == 210);
		CHECK(Callable->GetCallableValue() == 211);
		CHECK(Cast<UOverridingPartialObject>(Callable) == DerivedObj);

		CHECK(ITestPartialEventInterface::Execute_GetNativeEventValue(DerivedObj) == 212);
		CHECK(CallUFunction(DerivedObj, TEXT("GetCallableValue")) == 211);
		CHECK(CallUFunction(DerivedObj, TEXT("GetNativeEventValue")) == 212);

		TScriptInterface<ITestPartialCallableInterface> Script(DerivedObj);
		CHECK(Script.GetInterface() == Callable);
		CHECK(Script->GetCallableValue() == 211);
	}
	SECTION("Virtual UFUNCTIONs dispatch to the native override in the overriding partial")
	{
		CHECK(CallUFunction(BaseObj, TEXT("GetVirtualUFunctionValue")) == 100);
		CHECK(CallUFunction(DerivedObj, TEXT("GetVirtualUFunctionValue")) == 200);
		CHECK(CallUFunction(InheritedObj, TEXT("GetVirtualUFunctionValue")) == 200);
		CHECK(DerivedObj->FindFunction(FName("GetVirtualUFunctionValue")) == BaseObj->FindFunction(FName("GetVirtualUFunctionValue")));
	}
	SECTION("UFUNCTIONs of the base partial dispatch to the override")
	{
		CHECK(CallUFunction(DerivedObj, TEXT("GetKindUFunction")) == 2);
	}
	SECTION("UFUNCTIONs of the override are registered on its owner")
	{
		UFunction* Func = DerivedObj->FindFunction(FName("GetOverridingValue"));
		REQUIRE(Func != nullptr);
		CHECK(Func->GetOuterUClass() == UOverridingPartialObject::StaticClass());
		CHECK(CallUFunction(DerivedObj, TEXT("GetOverridingValue")) == 420);
	}
	SECTION("Subclasses without partials inherit the override")
	{
		CHECK(InheritedObj->GetPartial<FOverridablePartial>().GetKind() == 2);
		CHECK(Cast<ITestPartialCallableInterface>(InheritedObj)->GetCallableValue() == 211);
		CHECK(ITestPartialEventInterface::Execute_GetNativeEventValue(InheritedObj) == 212);
		CHECK(CallUFunction(InheritedObj, TEXT("GetOverridingValue")) == 420);
	}
	SECTION("Overrides of overrides")
	{
		FMoreDerivedOverridingPartial& Partial = MoreDerivedObj->GetPartial<FMoreDerivedOverridingPartial>();
		CHECK(&MoreDerivedObj->GetPartial<FOverridablePartial>() == &Partial);
		CHECK(Partial.GetKind() == 3);
		CHECK(CallUFunction(MoreDerivedObj, TEXT("GetKindUFunction")) == 3);
		CHECK(Cast<ITestPartialCallableInterface>(MoreDerivedObj)->GetCallableValue() == 211);
		CHECK(CallUFunction(MoreDerivedObj, TEXT("GetOverridingValue")) == 420);
		CHECK(MoreDerivedObj->GetPartial<FOverridingObjectExtraPartial>().ExtraValue == 55);
	}
	SECTION("CDOs construct the override")
	{
		CHECK(GetDefault<UOverridablePartialObject>()->GetPartial<FOverridablePartial>().GetKind() == 1);
		CHECK(GetDefault<UOverridingPartialObject>()->GetPartial<FOverridablePartial>().GetKind() == 2);
		CHECK(GetDefault<UMoreDerivedOverridingPartialObject>()->GetPartial<FOverridablePartial>().GetKind() == 3);
	}
	SECTION("BeginDestroy and destructors of the override run")
	{
		CollectGarbage(RF_NoFlags);

		const int32 BeginDestroyCountBefore = FOverridablePartial::BeginDestroyCount;
		const int32 MoreDerivedBeginDestroyCountBefore = FMoreDerivedOverridingPartial::MoreDerivedBeginDestroyCount;
		const int32 DestructCountBefore = FOverridingPartial::DestructCount;
		const int32 PrivateBeginDestroyCountBefore = FPrivateBeginDestroyPartial::BeginDestroyCount;
		TWeakObjectPtr<UObject> WeakBase = NewObject<UOverridablePartialObject>();
		TWeakObjectPtr<UObject> WeakDerived = NewObject<UOverridingPartialObject>();
		TWeakObjectPtr<UObject> WeakMoreDerived = NewObject<UMoreDerivedOverridingPartialObject>();
		CollectGarbage(RF_NoFlags);

		CHECK(!WeakBase.IsValid());
		CHECK(!WeakDerived.IsValid());
		CHECK(!WeakMoreDerived.IsValid());
		CHECK(FOverridablePartial::BeginDestroyCount == BeginDestroyCountBefore + 3);
		CHECK(FMoreDerivedOverridingPartial::MoreDerivedBeginDestroyCount == MoreDerivedBeginDestroyCountBefore + 1);
		CHECK(FOverridingPartial::DestructCount == DestructCountBefore + 2);
		CHECK(FPrivateBeginDestroyPartial::BeginDestroyCount == PrivateBeginDestroyCountBefore + 3);
	}
	SECTION("Overrides inherit a private BeginDestroy of the partial they override")
	{
		CHECK(BaseObj->GetPartial<FPrivateBeginDestroyPartial>().GetKind() == 1);
		CHECK(DerivedObj->GetPartial<FPrivateBeginDestroyPartial>().GetKind() == 2);
		CHECK(MoreDerivedObj->GetPartial<FPrivateBeginDestroyPartial>().GetKind() == 2);
	}

	CollectGarbage(RF_NoFlags);
}

// FFriendPartial and FFriendOverridePartial only compile when their owners befriend them, the checks make sure they reach the right object
TEST_CASE("Partials Friend Access", "[CoreUObject][Partials]")
{
	CollectGarbage(RF_NoFlags);

	UPartialFriendOwnerObject* Obj = NewObject<UPartialFriendOwnerObject>();
	UPartialFriendDerivedOwnerObject* DerivedObj = NewObject<UPartialFriendDerivedOwnerObject>();

	SECTION("Partials reach non-public members of their owner")
	{
		FFriendPartial& Partial = Obj->GetPartial<FFriendPartial>();
		CHECK(Partial.ReadOwner() == 55);
		Partial.SetOwnerPrivateValue(40);
		CHECK(Obj->GetPrivateOwnerValue() == 40);
		CHECK(Partial.GetOwnerSumUFunction() == 61);
	}
	SECTION("Partial UFUNCTIONs reach non-public members of their owner")
	{
		struct FSetParams
		{
			int32 NewValue = 0;
		};
		struct FReturnParams
		{
			int32 ReturnValue = 0;
		};

		UFunction* SetFunc = Obj->FindFunction(FName("SetOwnerPrivateValue"));
		REQUIRE(SetFunc != nullptr);
		FSetParams SetParams{ 50 };
		Obj->ProcessEvent(SetFunc, &SetParams);
		CHECK(Obj->GetPrivateOwnerValue() == 50);

		UFunction* SumFunc = Obj->FindFunction(FName("GetOwnerSumUFunction"));
		REQUIRE(SumFunc != nullptr);
		FReturnParams SumParams;
		Obj->ProcessEvent(SumFunc, &SumParams);
		CHECK(SumParams.ReturnValue == 71);
	}
	SECTION("Override partials reach non-public members of the subclass")
	{
		CHECK(DerivedObj->GetPartial<FFriendPartial>().ReadOwner() == 144);
		DerivedObj->GetPartial<FFriendPartial>().SetOwnerPrivateValue(1);
		CHECK(DerivedObj->GetPartial<FFriendOverridePartial>().ReadOwner() == 111);
	}

	CollectGarbage(RF_NoFlags);
}

TEST_CASE("Partials Replication", "[CoreUObject][Partials][Replication]")
{
	CollectGarbage(RF_NoFlags);

	using ENetFields = UPartialReplicationOwnerObject::ENetFields_Private;
	using EDerivedNetFields = UDerivedPartialReplicationOwnerObject::ENetFields_Private;

	UClass* OwnerClass = UPartialReplicationOwnerObject::StaticClass();
	UClass* DerivedClass = UDerivedPartialReplicationOwnerObject::StaticClass();
	// Validates the generated net fields against the runtime rep indices when VALIDATE_CLASS_REPS is set
	DerivedClass->SetUpRuntimeReplicationData();

	UPartialReplicationOwnerObject* Obj = NewObject<UPartialReplicationOwnerObject>();
	FReplicatedPartial& Partial = Obj->GetPartial<FReplicatedPartial>();

	SECTION("Partial properties follow the owner's properties, ordered by partial name")
	{
		CHECK((int32)ENetFields::OwnerReplicatedValue == 0);
		CHECK((int32)ENetFields::ExtraReplicatedValue == 1);
		CHECK((int32)ENetFields::PartialReplicatedValue == 2);
		CHECK((int32)ENetFields::PartialNotifiedValue == 3);
		CHECK((int32)ENetFields::PartialReplicatedArray_STATIC_ARRAY == 4);
		CHECK((int32)ENetFields::NETFIELD_REP_END == 5);
		CHECK((int32)EDerivedNetFields::DerivedReplicatedValue == 6);
	}
	SECTION("Generated net fields match the runtime rep indices")
	{
		auto CheckRepIndex = [](UClass* Class, const TCHAR* Name, int32 ExpectedIndex)
		{
			FProperty* Prop = Class->FindPropertyByName(FName(Name));
			REQUIRE(Prop != nullptr);
			CHECK(Prop->RepIndex == ExpectedIndex);
			REQUIRE(Class->ClassReps.IsValidIndex(ExpectedIndex));
			CHECK(Class->ClassReps[ExpectedIndex].Property == Prop);
		};
		CheckRepIndex(OwnerClass, TEXT("OwnerReplicatedValue"), (int32)ENetFields::OwnerReplicatedValue);
		CheckRepIndex(OwnerClass, TEXT("ExtraReplicatedValue"), (int32)ENetFields::ExtraReplicatedValue);
		CheckRepIndex(OwnerClass, TEXT("PartialReplicatedValue"), (int32)ENetFields::PartialReplicatedValue);
		CheckRepIndex(OwnerClass, TEXT("PartialNotifiedValue"), (int32)ENetFields::PartialNotifiedValue);
		CheckRepIndex(OwnerClass, TEXT("PartialReplicatedArray"), (int32)ENetFields::PartialReplicatedArray_STATIC_ARRAY);
		CheckRepIndex(DerivedClass, TEXT("DerivedReplicatedValue"), (int32)EDerivedNetFields::DerivedReplicatedValue);
		CHECK(OwnerClass->ClassReps.Num() == (int32)ENetFields::NETFIELD_REP_END + 1);
		CHECK(DerivedClass->ClassReps.Num() == (int32)EDerivedNetFields::NETFIELD_REP_END + 1);

		FProperty* NotReplicatedProp = OwnerClass->FindPropertyByName(FName("PartialNotReplicatedValue"));
		REQUIRE(NotReplicatedProp != nullptr);
		CHECK(!NotReplicatedProp->HasAnyPropertyFlags(CPF_Net));
	}
	SECTION("GetLifetimeReplicatedProps collects the properties of the partials")
	{
		TArray<FLifetimeProperty> LifetimeProps;
		DerivedClass->GetDefaultObject()->GetLifetimeReplicatedProps(LifetimeProps);

		TArray<int32> RepIndices;
		for (const FLifetimeProperty& LifetimeProp : LifetimeProps)
		{
			RepIndices.Add(LifetimeProp.RepIndex);
		}
		RepIndices.Sort();
		CHECK(RepIndices == TArray<int32>({ 0, 1, 2, 3, 4, 5, 6 }));
	}
	SECTION("RepNotify functions are found on the owner")
	{
		FProperty* NotifiedProp = OwnerClass->FindPropertyByName(FName("PartialNotifiedValue"));
		REQUIRE(NotifiedProp != nullptr);
		CHECK(NotifiedProp->HasAnyPropertyFlags(CPF_RepNotify));
		CHECK(NotifiedProp->GetRepNotifyFunc() == FName("OnRep_PartialNotifiedValue"));

		UFunction* RepNotifyFunc = OwnerClass->FindFunctionByName(NotifiedProp->GetRepNotifyFunc());
		REQUIRE(RepNotifyFunc != nullptr);
		Obj->ProcessEvent(RepNotifyFunc, nullptr);
		CHECK(Partial.OnRepCount == 1);
	}
	SECTION("RPCs are net fields of the owner")
	{
		UFunction* ServerFunc = OwnerClass->FindFunctionByName(FName("ServerSetValue"));
		UFunction* ClientFunc = OwnerClass->FindFunctionByName(FName("ClientNotify"));
		REQUIRE(ServerFunc != nullptr);
		REQUIRE(ClientFunc != nullptr);
		CHECK(ServerFunc->HasAllFunctionFlags(FUNC_Net | FUNC_NetServer | FUNC_NetReliable | FUNC_NetValidate | FUNC_Native));
		CHECK(ClientFunc->HasAllFunctionFlags(FUNC_Net | FUNC_NetClient | FUNC_Native));
		CHECK(!ClientFunc->HasAnyFunctionFlags(FUNC_NetReliable));
		CHECK(OwnerClass->NetFields.Contains(ServerFunc));
		CHECK(OwnerClass->NetFields.Contains(ClientFunc));
		// Iris walks NetFields of each class in the hierarchy, so a partial RPC must be listed once, on the owner only
		CHECK(!DerivedClass->NetFields.Contains(ServerFunc));
		CHECK(!DerivedClass->NetFields.Contains(ClientFunc));
		// Code keyed by the declaring class (RPC rate limits, config sections) must see the owner
		CHECK(ServerFunc->GetOuter() == OwnerClass);
		CHECK(ServerFunc->GetOwnerClass() == OwnerClass);
		CHECK(ClientFunc->GetOwnerClass() == OwnerClass);
		FProperty* PartialRepProp = OwnerClass->FindPropertyByName(FName("PartialReplicatedValue"));
		REQUIRE(PartialRepProp != nullptr);
		CHECK(PartialRepProp->GetOwnerClass() == OwnerClass);
	}
	SECTION("The legacy net cache finds partial RPCs on the owner and its subclasses")
	{
		UFunction* ServerFunc = OwnerClass->FindFunctionByName(FName("ServerSetValue"));
		UFunction* ClientFunc = OwnerClass->FindFunctionByName(FName("ClientNotify"));
		REQUIRE(ServerFunc != nullptr);
		REQUIRE(ClientFunc != nullptr);
		// Subclasses find the RPCs, like instances of subclasses of the owner do when they send them
		CHECK(DerivedClass->FindFunctionByName(FName("ServerSetValue")) == ServerFunc);
		CHECK(DerivedClass->FindFunctionByName(FName("ClientNotify")) == ClientFunc);

		// Sending looks the RPC up by field, receiving by index or checksum
		FClassNetCacheMgr NetCacheMgr;
		for (UClass* Class : { OwnerClass, DerivedClass })
		{
			const FClassNetCache* NetCache = NetCacheMgr.GetClassNetCache(Class);
			REQUIRE(NetCache != nullptr);
			for (UFunction* Func : { ServerFunc, ClientFunc })
			{
				const FFieldNetCache* FieldCache = NetCache->GetFromField(Func);
				REQUIRE(FieldCache != nullptr);
				CHECK(FieldCache->Field.Get<UFunction>() == Func);
				CHECK(NetCache->GetFromIndex(FieldCache->FieldNetIndex) == FieldCache);
				CHECK(NetCache->GetFromChecksum(FieldCache->FieldChecksum) == FieldCache);
			}
		}
	}
	SECTION("RPC wrappers reach the implementation through the owner")
	{
		// Objects run RPCs locally when nothing routes them remotely
		Partial.ServerSetValue(20);
		CHECK(Partial.PartialReplicatedValue == 20);

		// Failed validation drops the call
		Partial.ServerSetValue(-1);
		CHECK(Partial.PartialReplicatedValue == 20);

		Partial.ClientNotify(TEXT("Hello"));
		CHECK(Partial.LastClientMessage == TEXT("Hello"));
	}
	SECTION("RPC wrappers and thunks work on instances of subclasses of the owner")
	{
		UDerivedPartialReplicationOwnerObject* DerivedObj = NewObject<UDerivedPartialReplicationOwnerObject>();
		FReplicatedPartial& DerivedPartial = DerivedObj->GetPartial<FReplicatedPartial>();
		CHECK(&DerivedPartial.GetOwner() == DerivedObj);

		DerivedPartial.ServerSetValue(30);
		CHECK(DerivedPartial.PartialReplicatedValue == 30);
		DerivedPartial.ServerSetValue(-1);
		CHECK(DerivedPartial.PartialReplicatedValue == 30);
		DerivedPartial.ClientNotify(TEXT("Derived"));
		CHECK(DerivedPartial.LastClientMessage == TEXT("Derived"));

		// Received RPCs run through ProcessEvent with the function found on the class of the instance
		UFunction* ServerFunc = DerivedObj->FindFunctionChecked(FName("ServerSetValue"));
		struct FServerSetValueParams
		{
			int32 NewValue = 0;
		};
		FServerSetValueParams ServerParams{ 40 };
		DerivedObj->ProcessEvent(ServerFunc, &ServerParams);
		CHECK(DerivedPartial.PartialReplicatedValue == 40);

		UFunction* ClientFunc = DerivedObj->FindFunctionChecked(FName("ClientNotify"));
		struct FClientNotifyParams
		{
			FString Message;
		};
		FClientNotifyParams ClientParams{ TEXT("Received") };
		DerivedObj->ProcessEvent(ClientFunc, &ClientParams);
		CHECK(DerivedPartial.LastClientMessage == TEXT("Received"));

		// The partial of the base object is untouched
		CHECK(Partial.PartialReplicatedValue != 40);
	}
	SECTION("BlueprintNativeEvent wrapper and thunk call the implementation")
	{
		CHECK(Partial.GetPartialNativeEventValue(10) == 13);

		UFunction* EventFunc = OwnerClass->FindFunctionByName(FName("GetPartialNativeEventValue"));
		REQUIRE(EventFunc != nullptr);
		CHECK(EventFunc->HasAllFunctionFlags(FUNC_Event | FUNC_BlueprintEvent | FUNC_Native));

		struct FParams
		{
			int32 Value = 0;
			int32 ReturnValue = 0;
		};
		FParams Params{ 20 };
		Obj->ProcessEvent(EventFunc, &Params);
		CHECK(Params.ReturnValue == 23);
	}
	SECTION("BlueprintImplementableEvent wrapper calls the event")
	{
		UFunction* EventFunc = OwnerClass->FindFunctionByName(FName("OnPartialImplementableEvent"));
		REQUIRE(EventFunc != nullptr);
		CHECK(EventFunc->HasAllFunctionFlags(FUNC_Event | FUNC_BlueprintEvent));
		CHECK(!EventFunc->HasAnyFunctionFlags(FUNC_Native));

		// Without a blueprint implementation the event returns the default value
		CHECK(Partial.OnPartialImplementableEvent(5) == 0);
	}
#if WITH_PUSH_MODEL
	SECTION("The owner is the replicated base class")
	{
		CHECK(Obj->GetNetPushId() == uint64(int64(INDEX_NONE)));
	}
#endif

	CollectGarbage(RF_NoFlags);
}

TEST_CASE("Partials FunctionKinds", "[CoreUObject][Partials][UHT]")
{
	CollectGarbage(RF_NoFlags);

	UPartialFunctionKindsObject* Obj = NewObject<UPartialFunctionKindsObject>();
	REQUIRE(Obj != nullptr);
	UClass* OwnerClass = Obj->GetClass();
	FFunctionKindsPartial& Partial = Obj->GetPartial<FFunctionKindsPartial>();
	CHECK(&Partial.GetOwner() == Obj);

	SECTION("Static UFUNCTIONs call the partial's static function")
	{
		CHECK(FFunctionKindsPartial::StaticMultiply(3, 4) == 12);

		UFunction* Func = OwnerClass->FindFunctionByName(FName("StaticMultiply"));
		REQUIRE(Func != nullptr);
		CHECK(Func->HasAllFunctionFlags(FUNC_Static | FUNC_Native));

		struct FParams
		{
			int32 A = 0;
			int32 B = 0;
			int32 ReturnValue = 0;
		};
		FParams Params{ 6, 7 };
		Obj->ProcessEvent(Func, &Params);
		CHECK(Params.ReturnValue == 42);
	}
	SECTION("Exec UFUNCTIONs run from a command line")
	{
		UFunction* Func = OwnerClass->FindFunctionByName(FName("ExecSetValue"));
		REQUIRE(Func != nullptr);
		CHECK(Func->HasAllFunctionFlags(FUNC_Exec | FUNC_Native));

		FOutputDeviceNull Ar;
		CHECK(Obj->CallFunctionByNameWithArguments(TEXT("ExecSetValue 7"), Ar, nullptr, false));
		CHECK(Partial.Value == 7);
	}
	SECTION("Out params are written through ProcessEvent")
	{
		Partial.Value = 11;
		Partial.CallCount = 3;

		UFunction* Func = OwnerClass->FindFunctionByName(FName("GetValues"));
		REQUIRE(Func != nullptr);
		CHECK(Func->HasAllFunctionFlags(FUNC_HasOutParms | FUNC_Const));
		FProperty* OutValueProp = Func->FindPropertyByName(FName("OutValue"));
		REQUIRE(OutValueProp != nullptr);
		CHECK(OutValueProp->HasAllPropertyFlags(CPF_OutParm));

		struct FParams
		{
			int32 OutValue = 0;
			int32 OutCallCount = 0;
		};
		FParams Params;
		Obj->ProcessEvent(Func, &Params);
		CHECK(Params.OutValue == 11);
		CHECK(Params.OutCallCount == 3);
	}
	SECTION("Ref params are read and written through ProcessEvent")
	{
		UFunction* Func = OwnerClass->FindFunctionByName(FName("DoubleInPlace"));
		REQUIRE(Func != nullptr);
		FProperty* InOutProp = Func->FindPropertyByName(FName("InOutValue"));
		REQUIRE(InOutProp != nullptr);
		CHECK(InOutProp->HasAllPropertyFlags(CPF_OutParm | CPF_ReferenceParm));

		struct FParams
		{
			int32 InOutValue = 0;
		};
		FParams Params{ 21 };
		Obj->ProcessEvent(Func, &Params);
		CHECK(Params.InOutValue == 42);
	}
	SECTION("A UFUNCTION with a native overload next to it")
	{
		Partial.Value = 5;
		CHECK(Partial.Scale(0.5f) == 2.5f);

		UFunction* Func = OwnerClass->FindFunctionByName(FName("Scale"));
		REQUIRE(Func != nullptr);

		struct FParams
		{
			int32 Factor = 0;
			int32 ReturnValue = 0;
		};
		FParams Params{ 3 };
		Obj->ProcessEvent(Func, &Params);
		CHECK(Params.ReturnValue == 15);
	}
	SECTION("Native virtuals on the owner forward to the partial")
	{
		CHECK(Partial.bPostInitPropertiesForwarded);
	}

	CollectGarbage(RF_NoFlags);
}

TEST_CASE("Partials DelegateBindings", "[CoreUObject][Partials][UHT]")
{
	CollectGarbage(RF_NoFlags);

	UPartialFunctionKindsObject* Obj = NewObject<UPartialFunctionKindsObject>();
	REQUIRE(Obj != nullptr);
	Obj->AddToRoot();
	ON_SCOPE_EXIT{ Obj->RemoveFromRoot(); };
	FFunctionKindsPartial& Partial = Obj->GetPartial<FFunctionKindsPartial>();

	SECTION("BindDynamic binds the owner and calls the partial")
	{
		FTestPartialDelegate Delegate;
		Delegate.BindDynamic(&Partial, &FFunctionKindsPartial::HandleValue);
		CHECK(Delegate.IsBound());
		CHECK(Delegate.GetUObject() == Obj);
		CHECK(Delegate.GetFunctionName() == FName("HandleValue"));

		Delegate.Execute(12);
		CHECK(Partial.Value == 12);
		CHECK(Partial.CallCount == 1);
	}
	SECTION("Multicast AddDynamic, IsAlreadyBound, AddUniqueDynamic and RemoveDynamic")
	{
		FTestPartialMulticastDelegate Delegate;
		Delegate.AddDynamic(&Partial, &FFunctionKindsPartial::HandleValue);
		CHECK(Delegate.IsAlreadyBound(&Partial, &FFunctionKindsPartial::HandleValue));
		CHECK(Delegate.Contains(Obj, FName("HandleValue")));

		Delegate.AddUniqueDynamic(&Partial, &FFunctionKindsPartial::HandleValue);
		Delegate.Broadcast(13);
		CHECK(Partial.Value == 13);
		CHECK(Partial.CallCount == 1);

		Delegate.RemoveDynamic(&Partial, &FFunctionKindsPartial::HandleValue);
		CHECK(!Delegate.IsAlreadyBound(&Partial, &FFunctionKindsPartial::HandleValue));
		CHECK(!Delegate.IsBound());
	}
	SECTION("BindUFunction finds the partial function by name on the owner")
	{
		FTestPartialDelegate Delegate;
		Delegate.BindUFunction(Obj, GET_FUNCTION_NAME_CHECKED(FFunctionKindsPartial, HandleValue));
		Delegate.Execute(14);
		CHECK(Partial.Value == 14);

		FScriptDelegate ScriptDelegate;
		ScriptDelegate.BindUFunction(Obj, GET_FUNCTION_NAME_CHECKED(FFunctionKindsPartial, HandleValue));
		Partial.OnValueChanged.Add(ScriptDelegate);
		Partial.OnValueChanged.Broadcast(15);
		CHECK(Partial.Value == 15);
		CHECK(Partial.CallCount == 2);
	}
	SECTION("BlueprintAssignable delegates are reached through their property")
	{
		UClass* OwnerClass = Obj->GetClass();
		FMulticastDelegateProperty* Prop = CastField<FMulticastDelegateProperty>(OwnerClass->FindPropertyByName(FName("OnValueChanged")));
		REQUIRE(Prop != nullptr);
		CHECK(Prop->HasAllPropertyFlags(CPF_BlueprintAssignable));
		CHECK(Prop->ContainerPtrToValuePtr<void>(Obj) == &Partial.OnValueChanged);

		FScriptDelegate ScriptDelegate;
		ScriptDelegate.BindUFunction(Obj, GET_FUNCTION_NAME_CHECKED(FFunctionKindsPartial, HandleValue));
		Prop->AddDelegate(ScriptDelegate, Obj);
		CHECK(Partial.OnValueChanged.Contains(ScriptDelegate));

		Partial.OnValueChanged.Broadcast(16);
		CHECK(Partial.Value == 16);

		Prop->RemoveDelegate(ScriptDelegate, Obj);
		CHECK(!Partial.OnValueChanged.IsBound());

		FMulticastDelegateProperty* NestedProp = CastField<FMulticastDelegateProperty>(OwnerClass->FindPropertyByName(FName("OnNestedValueChanged")));
		REQUIRE(NestedProp != nullptr);
		CHECK(NestedProp->HasAllPropertyFlags(CPF_BlueprintAssignable));
		REQUIRE(NestedProp->SignatureFunction != nullptr);
		CHECK(NestedProp->SignatureFunction->NumParms == 1);

		Partial.OnNestedValueChanged.AddDynamic(&Partial, &FFunctionKindsPartial::HandleValue);
		Partial.OnNestedValueChanged.Broadcast(17);
		CHECK(Partial.Value == 17);
		Partial.OnNestedValueChanged.Clear();
	}
	SECTION("Native UObject delegates bind to partial member functions")
	{
		TDelegate<void()> Simple = TDelegate<void()>::CreateUObject(&Partial, &FFunctionKindsPartial::NativeHandleSimple);
		CHECK(Simple.IsBound());
		CHECK(Simple.GetUObject() == Obj);
		CHECK(Simple.IsBoundToObject(Obj));
		Simple.Execute();
		CHECK(Partial.CallCount == 1);

		// Payload variables follow the call arguments
		TDelegate<void(int32)> WithPayload;
		WithPayload.BindUObject(&Partial, &FFunctionKindsPartial::NativeHandleValue, 3);
		WithPayload.Execute(4);
		CHECK(Partial.Value == 7);
		CHECK(Partial.CallCount == 2);

		const FFunctionKindsPartial& ConstPartial = Partial;
		TDelegate<int32()> Getter = TDelegate<int32()>::CreateUObject(&ConstPartial, &FFunctionKindsPartial::NativeGetValue);
		CHECK(Getter.Execute() == 7);

		TMulticastDelegate<void()> Multicast;
		FDelegateHandle Handle = Multicast.AddUObject(&Partial, &FFunctionKindsPartial::NativeHandleSimple);
		Multicast.Broadcast();
		CHECK(Partial.CallCount == 3);

		// The binding tracks the owner, so removal by the owner works too
		Multicast.RemoveAll(Obj);
		CHECK(!Multicast.IsBound());

		TDelegate<void()> Raw = TDelegate<void()>::CreateRaw(&Partial, &FFunctionKindsPartial::NativeHandleSimple);
		Raw.Execute();
		CHECK(Partial.CallCount == 4);
	}
	SECTION("Native UObject delegates bound to partials key timers by the owner")
	{
		// FTimerManager files timers under GetObjectForTimerManager, and ClearAllTimersForObject(Owner) looks them up with the owner
		TDelegate<void()> Simple = TDelegate<void()>::CreateUObject(&Partial, &FFunctionKindsPartial::NativeHandleSimple);
		CHECK(Simple.GetObjectForTimerManager() == Obj);

		TDelegate<void(int32)> WithPayload = TDelegate<void(int32)>::CreateUObject(&Partial, &FFunctionKindsPartial::NativeHandleValue, 3);
		CHECK(WithPayload.GetObjectForTimerManager() == Obj);

		const FFunctionKindsPartial& ConstPartial = Partial;
		TDelegate<int32()> Getter = TDelegate<int32()>::CreateUObject(&ConstPartial, &FFunctionKindsPartial::NativeGetValue);
		CHECK(Getter.GetObjectForTimerManager() == Obj);

		// Input components keep their bindings in shared delegates, which match the owner the same way
		TSharedPtr<TDelegate<void()>> Shared = MakeShared<TDelegate<void()>>(TDelegate<void()>::CreateUObject(&Partial, &FFunctionKindsPartial::NativeHandleSimple));
		CHECK(Shared->IsBoundToObject(Obj));
		CHECK(Shared->GetUObject() == Obj);
		CHECK(Shared->ExecuteIfBound());
		CHECK(Partial.CallCount == 1);

		UPartialFunctionKindsObject* TempObj = NewObject<UPartialFunctionKindsObject>();
		TDelegate<void()> TempDelegate = TDelegate<void()>::CreateUObject(&TempObj->GetPartial<FFunctionKindsPartial>(), &FFunctionKindsPartial::NativeHandleSimple);
		CHECK(TempDelegate.GetObjectForTimerManager() == TempObj);
		TempObj->MarkAsGarbage();
		CollectGarbage(RF_NoFlags);
		CHECK(TempDelegate.GetObjectForTimerManager() == nullptr);
	}
	SECTION("Native UObject delegates unbind when the owner is collected")
	{
		UPartialFunctionKindsObject* TempObj = NewObject<UPartialFunctionKindsObject>();
		TDelegate<void()> Simple = TDelegate<void()>::CreateUObject(&TempObj->GetPartial<FFunctionKindsPartial>(), &FFunctionKindsPartial::NativeHandleSimple);
		CHECK(Simple.IsBound());

		TempObj->MarkAsGarbage();
		CollectGarbage(RF_NoFlags);
		CHECK(!Simple.IsBound());
		CHECK(!Simple.ExecuteIfBound());
	}
	SECTION("Native UObject delegates match both the partial and the owner")
	{
		TMulticastDelegate<void()> Multicast;
		Multicast.AddUObject(&Partial, &FFunctionKindsPartial::NativeHandleSimple);
		CHECK(Multicast.IsBoundToObject(&Partial));
		CHECK(Multicast.IsBoundToObject(Obj));

		// The same partial of another object doesn't match
		UPartialFunctionKindsObject* OtherObj = NewObject<UPartialFunctionKindsObject>();
		FFunctionKindsPartial& OtherPartial = OtherObj->GetPartial<FFunctionKindsPartial>();
		CHECK(!Multicast.IsBoundToObject(&OtherPartial));
		CHECK(!Multicast.IsBoundToObject(OtherObj));
		Multicast.RemoveAll(&OtherPartial);
		CHECK(Multicast.IsBound());

		// Code in the partial unbinds with its own this
		Multicast.RemoveAll(&Partial);
		CHECK(!Multicast.IsBound());
		Multicast.Broadcast();
		CHECK(Partial.CallCount == 0);

		// Copies of the binding match the same way
		TDelegate<void()> Simple = TDelegate<void()>::CreateUObject(&Partial, &FFunctionKindsPartial::NativeHandleSimple);
		TDelegate<void()> Copy = Simple;
		CHECK(Copy.IsBoundToObject(&Partial));
		CHECK(Copy.IsBoundToObject(Obj));
		CHECK(Copy.GetUObject() == Obj);
		Copy.Execute();
		CHECK(Partial.CallCount == 1);
	}

	CollectGarbage(RF_NoFlags);
}

TEST_CASE("Partials ConfigAndDeprecated", "[CoreUObject][Partials][UHT]")
{
	CollectGarbage(RF_NoFlags);

	UPartialFunctionKindsObject* Obj = NewObject<UPartialFunctionKindsObject>();
	REQUIRE(Obj != nullptr);
	UClass* OwnerClass = Obj->GetClass();
	FFunctionKindsPartial& Partial = Obj->GetPartial<FFunctionKindsPartial>();

	SECTION("Config properties load into the partial")
	{
		FProperty* ConfigProp = OwnerClass->FindPropertyByName(FName("ConfigValue"));
		REQUIRE(ConfigProp != nullptr);
		CHECK(ConfigProp->HasAllPropertyFlags(CPF_Config));
		CHECK(OwnerClass->HasAnyClassFlags(CLASS_Config));
		CHECK(Partial.ConfigValue == 5);

		FConfigFile File;
		File.SetString(*OwnerClass->GetPathName(), TEXT("ConfigValue"), TEXT("42"));
		UObject::FLoadConfigParams Params;
		Params.OverrideFile_NoThreadSafety = &File;
		Obj->LoadConfig(Params);
		CHECK(Partial.ConfigValue == 42);
	}
	SECTION("Deprecated properties keep their flags and are reachable through reflection")
	{
		// Like on classes, the _DEPRECATED suffix is left out of the property name
		FIntProperty* OldProp = CastField<FIntProperty>(OwnerClass->FindPropertyByName(FName("OldValue")));
		REQUIRE(OldProp != nullptr);
		CHECK(OldProp->HasAllPropertyFlags(CPF_Deprecated));
		CHECK(OldProp->GetPropertyValue_InContainer(Obj) == 7);

		FIntProperty* DeprecatedProp = CastField<FIntProperty>(OwnerClass->FindPropertyByName(FName("DeprecatedValue")));
		REQUIRE(DeprecatedProp != nullptr);
		CHECK(DeprecatedProp->GetPropertyValue_InContainer(Obj) == 6);
	}

	CollectGarbage(RF_NoFlags);
}

TEST_CASE("Partials GCReachability", "[CoreUObject][Partials][UHT]")
{
	CollectGarbage(RF_NoFlags);

	UPartialFunctionKindsObject* Obj = NewObject<UPartialFunctionKindsObject>();
	REQUIRE(Obj != nullptr);
	Obj->AddToRoot();
	ON_SCOPE_EXIT{ Obj->RemoveFromRoot(); };
	FFunctionKindsPartial& Partial = Obj->GetPartial<FFunctionKindsPartial>();

	TWeakObjectPtr<UObject> WeakReferenced = NewObject<UTestPartialObject>();
	Partial.ReferencedObject = WeakReferenced.Get();

	// Only the partial's property keeps it alive
	CollectGarbage(RF_NoFlags);
	CHECK(WeakReferenced.IsValid());
	CHECK(Partial.ReferencedObject == WeakReferenced.Get());

	Partial.ReferencedObject = nullptr;
	CollectGarbage(RF_NoFlags);
	CHECK(!WeakReferenced.IsValid());
}

TEST_CASE("Partials FunctionOnly", "[CoreUObject][Partials][UFunctions]")
{
	CollectGarbage(RF_NoFlags);

	UClass* BaseClass = UFunctionOnlyPartialObject::StaticClass();
	UClass* DerivedClass = UDerivedFunctionOnlyPartialObject::StaticClass();

	SECTION("Classes are marked as having partials even though the partial needs no memory")
	{
		CHECK(BaseClass->GetPropertiesStartOffset() < 0);
		CHECK(DerivedClass->GetPropertiesStartOffset() == BaseClass->GetPropertiesStartOffset());
	}

	SECTION("The partial function is linked once and found from the derived class")
	{
		int32 FunctionCount = 0;
		for (TFieldIterator<UFunction> It(BaseClass, EFieldIteratorFlags::ExcludeSuper); It; ++It)
		{
			if (It->GetFName() == FName("GetFunctionOnlyValue"))
			{
				++FunctionCount;
			}
		}
		CHECK(FunctionCount == 1);

		UFunction* Function = DerivedClass->FindFunctionByName(FName("GetFunctionOnlyValue"));
		REQUIRE(Function != nullptr);
		CHECK(Function->GetOuter() == BaseClass);

		UObject* Obj = NewObject<UDerivedFunctionOnlyPartialObject>();
		struct { int32 ReturnValue; } Params = { 0 };
		Obj->ProcessEvent(Function, &Params);
		CHECK(Params.ReturnValue == 42);
	}

	SECTION("BeginDestroy and destructor run for base and derived instances")
	{
		const int32 BeginDestroyCountBefore = FFunctionOnlyPartial::BeginDestroyCount;
		const int32 DestructCountBefore = FFunctionOnlyPartial::DestructCount;
		TWeakObjectPtr<UObject> WeakBase = NewObject<UFunctionOnlyPartialObject>();
		TWeakObjectPtr<UObject> WeakDerived = NewObject<UDerivedFunctionOnlyPartialObject>();

		CollectGarbage(RF_NoFlags);

		CHECK(!WeakBase.IsValid());
		CHECK(!WeakDerived.IsValid());
		CHECK(FFunctionOnlyPartial::BeginDestroyCount == BeginDestroyCountBefore + 2);
		CHECK(FFunctionOnlyPartial::DestructCount == DestructCountBefore + 2);
	}

	CollectGarbage(RF_NoFlags);
}

// A partial registered after its class was constructed (from a module loaded later) has no memory in objects of the class,
// so registration must report it (ensure) and leave the partial unlinked and the class untouched
TEST_CASE("Partials LateRegistration", "[CoreUObject][Partials]")
{
	CollectGarbage(RF_NoFlags);

	UClass* Class = UNativeOnlyPartialObject::StaticClass();
	REQUIRE(Class->HasAnyClassFlags(CLASS_Constructed));
	REQUIRE(Class->HasPartials());
	const int32 StartOffsetBefore = Class->GetPropertiesStartOffset();

	UE::CoreUObject::Private::FPartialClass LatePartial;
	LatePartial.Name = TEXT("FLatePartial");
	LatePartial.Size = 4;
	LatePartial.Alignment = 4;

	REQUIRE_ENSURE(LatePartial.LinkToClass(*Class));

	// Left unlinked, and the class layout is untouched
	CHECK(LatePartial.NextPartial == nullptr);
	CHECK(LatePartial.OverriddenPartial == nullptr);
	CHECK(LatePartial.PartialOffset == MAX_int32);
	CHECK(Class->GetPropertiesStartOffset() == StartOffsetBefore);

	// Objects of the class still get their registered partials
	UNativeOnlyPartialObject* Obj = NewObject<UNativeOnlyPartialObject>();
	FNativeOnlyPartial& Partial = Obj->GetPartial<FNativeOnlyPartial>();
	CHECK((uint8*)&Partial + sizeof(FNativeOnlyPartial) <= (uint8*)Obj);
	CHECK(Partial.NativeA == 0x1111);
	CHECK(Partial.NativeB == 0x2222);
	CHECK(Obj->OwnerValue == 3);

	CollectGarbage(RF_NoFlags);
}

// Partials can be in other modules than their class when the modules are loaded and initialized together. The class
// (in FoundationTestsPartialOwner) is laid out with the partial of its own module and the partials in this module
TEST_CASE("Partials CrossModule", "[CoreUObject][Partials][UHT]")
{
	CollectGarbage(RF_NoFlags);

	struct FReturnParams
	{
		int32 ReturnValue = 0;
	};
	auto CallUFunction = [](UObject* Obj, const TCHAR* Name)
	{
		UFunction* Func = Obj->FindFunction(FName(Name));
		REQUIRE(Func != nullptr);
		FReturnParams Params;
		Obj->ProcessEvent(Func, &Params);
		return Params.ReturnValue;
	};

	UClass* Class = UCrossModulePartialOwnerObject::StaticClass();
	REQUIRE(Class->HasPartials());
	REQUIRE(Class->GetOutermost() != UCrossModuleDerivedPartialOwnerObject::StaticClass()->GetOutermost());

	UCrossModulePartialOwnerObject* Obj = NewObject<UCrossModulePartialOwnerObject>();
	FCrossModuleOwnerModulePartial& OwnerModulePartial = Obj->GetPartial<FCrossModuleOwnerModulePartial>();
	FCrossModulePartial& Partial = Obj->GetPartial<FCrossModulePartial>();
	FCrossModuleAnotherPartial& AnotherPartial = Obj->GetPartial<FCrossModuleAnotherPartial>();

	SECTION("All partials have memory of their own in front of the object")
	{
		CHECK((uint8*)&OwnerModulePartial + sizeof(FCrossModuleOwnerModulePartial) <= (uint8*)Obj);
		CHECK((uint8*)&Partial + sizeof(FCrossModulePartial) <= (uint8*)Obj);
		CHECK((uint8*)&AnotherPartial + sizeof(FCrossModuleAnotherPartial) <= (uint8*)Obj);
		CHECK((void*)&Partial != (void*)&OwnerModulePartial);
		CHECK((void*)&Partial != (void*)&AnotherPartial);
		CHECK((void*)&AnotherPartial != (void*)&OwnerModulePartial);

		CHECK(Obj->OwnerValue == 7);
		CHECK(OwnerModulePartial.OwnerModuleValue == 21);
		CHECK(Partial.CrossModuleValue == 31);
		CHECK(Partial.CrossModuleString == TEXT("CrossModule"));
		CHECK(AnotherPartial.AnotherValue == 41);
		CHECK(&Partial.GetOwner() == Obj);
		CHECK(&AnotherPartial.GetOwner() == Obj);
	}
	SECTION("Properties are registered on the class")
	{
		FIntProperty* OwnerModuleProp = FindFProperty<FIntProperty>(Class, TEXT("OwnerModuleValue"));
		FIntProperty* CrossModuleProp = FindFProperty<FIntProperty>(Class, TEXT("CrossModuleValue"));
		FStrProperty* CrossModuleStringProp = FindFProperty<FStrProperty>(Class, TEXT("CrossModuleString"));
		FInt64Property* AnotherProp = FindFProperty<FInt64Property>(Class, TEXT("AnotherValue"));
		REQUIRE(OwnerModuleProp != nullptr);
		REQUIRE(CrossModuleProp != nullptr);
		REQUIRE(CrossModuleStringProp != nullptr);
		REQUIRE(AnotherProp != nullptr);

		CHECK(OwnerModuleProp->ContainerPtrToValuePtr<int32>(Obj) == &OwnerModulePartial.OwnerModuleValue);
		CHECK(CrossModuleProp->ContainerPtrToValuePtr<int32>(Obj) == &Partial.CrossModuleValue);
		CHECK(CrossModuleStringProp->ContainerPtrToValuePtr<FString>(Obj) == &Partial.CrossModuleString);
		CHECK(AnotherProp->ContainerPtrToValuePtr<int64>(Obj) == &AnotherPartial.AnotherValue);

		CrossModuleProp->SetPropertyValue_InContainer(Obj, 50);
		CHECK(Partial.CrossModuleValue == 50);
	}
	SECTION("Functions are registered on the class")
	{
		CHECK(CallUFunction(Obj, TEXT("GetKindUFunction")) == 1);
		CHECK(CallUFunction(Obj, TEXT("GetOwnerAndPartialValue")) == 38);
		Obj->OwnerValue = 10;
		CHECK(CallUFunction(Obj, TEXT("GetOwnerAndPartialValue")) == 41);
		CHECK(Obj->FindFunction(FName("GetDerivedOwnerValue")) == nullptr);
	}
	SECTION("Interfaces are registered on the class")
	{
		CHECK(Class->ImplementsInterface(UCrossModulePartialInterface::StaticClass()));
		ICrossModulePartialInterface* Interface = Cast<ICrossModulePartialInterface>(Obj);
		REQUIRE(Interface != nullptr);
		CHECK(Interface == static_cast<ICrossModulePartialInterface*>(&Partial));
		CHECK(Interface->GetCrossModuleValue() == 32);
		CHECK(Cast<UCrossModulePartialOwnerObject>(Interface) == Obj);
		CHECK(CallUFunction(Obj, TEXT("GetCrossModuleValue")) == 32);
	}
	SECTION("Subclass in this module overrides the partial from the module of its base class")
	{
		UCrossModuleDerivedPartialOwnerObject* Derived = NewObject<UCrossModuleDerivedPartialOwnerObject>();
		FCrossModuleOverridingPartial& Overriding = Derived->GetPartial<FCrossModuleOverridingPartial>();
		CHECK(&Derived->GetPartial<FCrossModuleOwnerModulePartial>() == &Overriding);
		CHECK(Derived->GetPartial<FCrossModuleOwnerModulePartial>().GetKind() == 2);
		CHECK(Overriding.OwnerModuleValue == 21);
		CHECK(&Overriding.GetOwner() == Derived);
		CHECK(CallUFunction(Derived, TEXT("GetKindUFunction")) == 2);
		CHECK(CallUFunction(Derived, TEXT("GetDerivedOwnerValue")) == 100);

		// The partials of the base class from this module are inherited too
		CHECK(Derived->GetPartial<FCrossModulePartial>().CrossModuleValue == 31);
		CHECK(Derived->GetPartial<FCrossModuleAnotherPartial>().AnotherValue == 41);
		CHECK(Cast<ICrossModulePartialInterface>(Derived) == static_cast<ICrossModulePartialInterface*>(&Derived->GetPartial<FCrossModulePartial>()));
		CHECK(CallUFunction(Derived, TEXT("GetOwnerAndPartialValue")) == 38);
	}
	SECTION("An exported BeginDestroy of a partial runs for the class and for a subclass in this module")
	{
		Obj->AddToRoot();
		CollectGarbage(RF_NoFlags);

		const int32 BeginDestroyCountBefore = FCrossModuleExportedBeginDestroyPartial::BeginDestroyCount;
		TWeakObjectPtr<UObject> WeakBase = NewObject<UCrossModulePartialOwnerObject>();
		TWeakObjectPtr<UObject> WeakDerived = NewObject<UCrossModuleDerivedPartialOwnerObject>();
		CollectGarbage(RF_NoFlags);
		Obj->RemoveFromRoot();

		CHECK(!WeakBase.IsValid());
		CHECK(!WeakDerived.IsValid());
		CHECK(FCrossModuleExportedBeginDestroyPartial::BeginDestroyCount == BeginDestroyCountBefore + 2);
	}

	CollectGarbage(RF_NoFlags);
}

// FoundationTestsPartialOnly has no reflected type but the partial, which is still registered and linked to its class
TEST_CASE("Partials PartialOnlyModule", "[CoreUObject][Partials][UHT]")
{
	CollectGarbage(RF_NoFlags);

	UClass* Class = UPartialOnlyModuleOwnerObject::StaticClass();
	REQUIRE(Class->HasPartials());
	const FIntProperty* Property = FindFProperty<FIntProperty>(Class, TEXT("PartialOnlyValue"));
	REQUIRE(Property != nullptr);

	UPartialOnlyModuleOwnerObject* Obj = NewObject<UPartialOnlyModuleOwnerObject>();
	FPartialOnlyModulePartial& Partial = Obj->GetPartial<FPartialOnlyModulePartial>();
	CHECK(Partial.PartialOnlyValue == 31);
	CHECK(Property->ContainerPtrToValuePtr<int32>(Obj) == &Partial.PartialOnlyValue);

	CollectGarbage(RF_NoFlags);
}

// CLASS_HasInstancedReference is what makes objects instance the subobjects of their template. UHT sets it from the properties of the
// class, so the runtime adds it for instanced properties in partials, also for subclasses and for partials in other modules
TEST_CASE("Partials InstancedReference", "[CoreUObject][Partials]")
{
	CollectGarbage(RF_NoFlags);

	SECTION("Class flag")
	{
		CHECK(UInstancedPartialOwnerObject::StaticClass()->HasAnyClassFlags(CLASS_HasInstancedReference));
		CHECK(UDerivedInstancedPartialOwnerObject::StaticClass()->HasAnyClassFlags(CLASS_HasInstancedReference));
		CHECK(UCrossModulePartialOwnerObject::StaticClass()->HasAnyClassFlags(CLASS_HasInstancedReference));
		CHECK(UCrossModuleDerivedPartialOwnerObject::StaticClass()->HasAnyClassFlags(CLASS_HasInstancedReference));

		// Partials without instanced properties don't set it
		CHECK(!UConstPartialOwnerObject::StaticClass()->HasAnyClassFlags(CLASS_HasInstancedReference));
		CHECK(!UDerivedConstPartialOwnerObject::StaticClass()->HasAnyClassFlags(CLASS_HasInstancedReference));
	}

	auto TestInstancing = [](UClass* Class)
	{
		UInstancedPartialOwnerObject* Template = NewObject<UInstancedPartialOwnerObject>(GetTransientPackage(), Class);
		FInstancedReferencePartial& TemplatePartial = Template->GetPartial<FInstancedReferencePartial>();
		TemplatePartial.Subobject = NewObject<UInstancedPartialSubobject>(Template);
		TemplatePartial.Subobject->Value = 5;
		TemplatePartial.Subobjects.Add(NewObject<UInstancedPartialSubobject>(Template));
		TemplatePartial.Subobjects[0]->Value = 6;

		UInstancedPartialOwnerObject* Obj = NewObject<UInstancedPartialOwnerObject>(GetTransientPackage(), Class, NAME_None, RF_NoFlags, Template);
		FInstancedReferencePartial& Partial = Obj->GetPartial<FInstancedReferencePartial>();

		// The object gets its own copies of the subobjects instead of sharing the ones of the template
		REQUIRE(Partial.Subobject != nullptr);
		CHECK(Partial.Subobject != TemplatePartial.Subobject);
		CHECK(Partial.Subobject->GetOuter() == Obj);
		CHECK(Partial.Subobject->Value == 5);

		REQUIRE(Partial.Subobjects.Num() == 1);
		REQUIRE(Partial.Subobjects[0] != nullptr);
		CHECK(Partial.Subobjects[0] != TemplatePartial.Subobjects[0]);
		CHECK(Partial.Subobjects[0]->GetOuter() == Obj);
		CHECK(Partial.Subobjects[0]->Value == 6);
	};

	SECTION("Subobjects of the template are instanced")
	{
		TestInstancing(UInstancedPartialOwnerObject::StaticClass());
	}

	SECTION("Subobjects of the template are instanced for a subclass")
	{
		TestInstancing(UDerivedInstancedPartialOwnerObject::StaticClass());
	}

	SECTION("Partial in another module than the class")
	{
		UCrossModulePartialOwnerObject* Template = NewObject<UCrossModulePartialOwnerObject>();
		Template->GetPartial<FCrossModuleAnotherPartial>().AnotherSubobject = NewObject<UInstancedPartialSubobject>(Template);

		UCrossModulePartialOwnerObject* Obj = NewObject<UCrossModulePartialOwnerObject>(GetTransientPackage(), NAME_None, RF_NoFlags, Template);
		UObject* Subobject = Obj->GetPartial<FCrossModuleAnotherPartial>().AnotherSubobject;
		REQUIRE(Subobject != nullptr);
		CHECK(Subobject != Template->GetPartial<FCrossModuleAnotherPartial>().AnotherSubobject);
		CHECK(Subobject->GetOuter() == Obj);
	}

	CollectGarbage(RF_NoFlags);
}

// Live coding registers unchanged partials again after their class was constructed. They take over the layout of the partial the
// class was constructed with instead of failing like a late registration
TEST_CASE("Partials RelinkUnchanged", "[CoreUObject][Partials]")
{
	UClass* Class = UNativeOnlyPartialObject::StaticClass();
	REQUIRE(Class->HasAnyClassFlags(CLASS_Constructed));
	const int32 StartOffsetBefore = Class->GetPropertiesStartOffset();

	int32 ReloadedPartialOffset = MAX_int32;
	UE::CoreUObject::Private::FPartialClass ReloadedPartial;
	ReloadedPartial.Name = TEXT("FNativeOnlyPartial");
	ReloadedPartial.PartialOffsetPtr = &ReloadedPartialOffset;

	SECTION("Same name")
	{
		const UE::CoreUObject::Private::FPartialClass* LinkedPartial = Class->Partials;
		while (LinkedPartial && FCString::Strcmp(LinkedPartial->Name, ReloadedPartial.Name) != 0)
		{
			LinkedPartial = LinkedPartial->NextPartial;
		}
		REQUIRE(LinkedPartial != nullptr);

		CHECK(ReloadedPartial.RelinkUnchanged(*Class));
		CHECK(ReloadedPartial.PartialOffset == LinkedPartial->PartialOffset);
		CHECK(ReloadedPartialOffset == FNativeOnlyPartial::PartialOffset);

		// The class keeps the partials it was constructed with
		CHECK(ReloadedPartial.NextPartial == nullptr);
		CHECK(Class->Partials != &ReloadedPartial);
	}

	SECTION("Unknown name")
	{
		ReloadedPartial.Name = TEXT("FUnknownPartial");
		CHECK(!ReloadedPartial.RelinkUnchanged(*Class));
		CHECK(ReloadedPartial.PartialOffset == MAX_int32);
		CHECK(ReloadedPartialOffset == MAX_int32);
	}

	CHECK(Class->GetPropertiesStartOffset() == StartOffsetBefore);
}

// The partials are constructed before the owner's constructor, like members would be, so the owner's constructor can read and write them
// and create default subobjects for them. They read the owner in PostInitProperties
TEST_CASE("Partials Constructor", "[CoreUObject][Partials]")
{
	CollectGarbage(RF_NoFlags);

	const UConstructedPartialObject* CDO = GetDefault<UConstructedPartialObject>();
	const FConstructedPartial& CDOPartial = CDO->GetPartial<FConstructedPartial>();
	CHECK(CDOPartial.SeenOwnerCtorValue == 2);
	CHECK(CDOPartial.OwnerWrittenValue == 4);
	CHECK(CDOPartial.NativeValue == 3);
	CHECK(CDO->SeenPartialNativeValue == 3);
	REQUIRE(CDOPartial.Subobject != nullptr);
	CHECK(CDOPartial.Subobject->GetOuter() == CDO);

	UConstructedPartialObject* Obj = NewObject<UConstructedPartialObject>();
	const FConstructedPartial& Partial = Obj->GetPartial<FConstructedPartial>();
	CHECK(Partial.SeenOwnerCtorValue == 2);
	CHECK(Partial.OwnerWrittenValue == 4);
	CHECK(Partial.NativeValue == 3);
	CHECK(Obj->SeenPartialNativeValue == 3);
	REQUIRE(Partial.Subobject != nullptr);
	CHECK(Partial.Subobject != CDOPartial.Subobject);
	CHECK(Partial.Subobject->GetOuter() == Obj);
	CHECK(Partial.Subobject->GetFName() == TEXT("PartialSubobject"));
	CHECK(Partial.Subobject->SubobjectValue == 5);

	// The subobject is only referenced from the partial
	TWeakObjectPtr<UPartialDefaultSubobject> WeakSubobject = Partial.Subobject;
	Obj->AddToRoot();
	CollectGarbage(RF_NoFlags);
	CHECK(WeakSubobject.IsValid());
	Obj->RemoveFromRoot();

	CollectGarbage(RF_NoFlags);
}

// The partial's UPROPERTYs are copied from the archetype after the constructors run, like the owner's, so defaults overridden in an
// archetype other than the native CDO (a Blueprint CDO, a template) reach new instances. Members that aren't UPROPERTYs keep what the
// constructors wrote, and a default subobject referenced from the partial is handled exactly like one referenced from the owner
TEST_CASE("Partials Archetype Defaults", "[CoreUObject][Partials]")
{
	CollectGarbage(RF_NoFlags);

	UConstructedPartialObject* Template = NewObject<UConstructedPartialObject>();
	FConstructedPartial& TemplatePartial = Template->GetPartial<FConstructedPartial>();
	TemplatePartial.OwnerWrittenValue = 40;
	TemplatePartial.NativeValue = 41;
	REQUIRE(TemplatePartial.Subobject != nullptr);
	REQUIRE(Template->OwnerSubobject != nullptr);
	TemplatePartial.Subobject->SubobjectValue = 42;
	Template->OwnerSubobject->SubobjectValue = 42;

	UConstructedPartialObject* Obj = NewObject<UConstructedPartialObject>(GetTransientPackage(), NAME_None, RF_NoFlags, Template);
	const FConstructedPartial& Partial = Obj->GetPartial<FConstructedPartial>();
	CHECK(Partial.OwnerWrittenValue == 40);
	CHECK(Partial.SeenOwnerCtorValue == 2);
	CHECK(Partial.NativeValue == 3);
	CHECK(Obj->SeenPartialNativeValue == 3);
	REQUIRE(Partial.Subobject != nullptr);
	REQUIRE(Obj->OwnerSubobject != nullptr);
	CHECK((Partial.Subobject == TemplatePartial.Subobject) == (Obj->OwnerSubobject == Template->OwnerSubobject));
	CHECK((Partial.Subobject->GetOuter() == Obj) == (Obj->OwnerSubobject->GetOuter() == Obj));
	CHECK(Partial.Subobject->SubobjectValue == Obj->OwnerSubobject->SubobjectValue);

	// The native CDO is unchanged
	const FConstructedPartial& CDOPartial = GetDefault<UConstructedPartialObject>()->GetPartial<FConstructedPartial>();
	CHECK(CDOPartial.OwnerWrittenValue == 4);
	CHECK(CDOPartial.NativeValue == 3);

	CollectGarbage(RF_NoFlags);
}

// A partial constructor taking the FObjectInitializer gets the one of its owner. The owner's constructor creates the partial's default
// subobject, and a subclass constructor overrides what the base class constructor wrote to the partial
TEST_CASE("Partials ObjectInitializer Constructor", "[CoreUObject][Partials]")
{
	CollectGarbage(RF_NoFlags);

	const ULifecyclePartialObject* CDO = GetDefault<ULifecyclePartialObject>();
	const FLifecyclePartial& CDOPartial = CDO->GetPartial<FLifecyclePartial>();
	CHECK(CDOPartial.OwnerWrittenValue == 7);
	CHECK(CDOPartial.bInitializerIsForOwner);
	REQUIRE(CDOPartial.Subobject != nullptr);
	CHECK(CDOPartial.Subobject->GetOuter() == CDO);
	CHECK(CDOPartial.Subobject->IsDefaultSubobject());

	ULifecyclePartialObject* Obj = NewObject<ULifecyclePartialObject>();
	const FLifecyclePartial& Partial = Obj->GetPartial<FLifecyclePartial>();
	CHECK(Partial.OwnerWrittenValue == 7);
	CHECK(Partial.bInitializerIsForOwner);
	REQUIRE(Partial.Subobject != nullptr);
	CHECK(Partial.Subobject != CDOPartial.Subobject);
	CHECK(Partial.Subobject->GetOuter() == Obj);
	CHECK(Partial.Subobject->GetFName() == TEXT("LifecycleSubobject"));
	CHECK(Partial.Subobject->IsDefaultSubobject());
	CHECK(Partial.Subobject->GetArchetype() == CDOPartial.Subobject);
	CHECK(Partial.Subobject->SubobjectValue == 7);

	// The subobject is only referenced from the partial
	TWeakObjectPtr<UPartialDefaultSubobject> WeakSubobject = Partial.Subobject;
	Obj->AddToRoot();
	CollectGarbage(RF_NoFlags);
	CHECK(WeakSubobject.IsValid());
	Obj->RemoveFromRoot();

	// The override is constructed with the constructor it inherits, in place of the base partial
	CHECK(GetDefault<UDerivedLifecyclePartialObject>()->GetPartial<FLifecyclePartial>().OwnerWrittenValue == 8);
	UDerivedLifecyclePartialObject* DerivedObj = NewObject<UDerivedLifecyclePartialObject>();
	const FLifecyclePartial& OverridingPartial = DerivedObj->GetPartial<FLifecyclePartial>();
	CHECK(OverridingPartial.OwnerWrittenValue == 8);
	CHECK(OverridingPartial.bInitializerIsForOwner);
	REQUIRE(OverridingPartial.Subobject != nullptr);
	CHECK(OverridingPartial.Subobject->GetOuter() == DerivedObj);
	CHECK(OverridingPartial.Subobject->GetArchetype() == GetDefault<UDerivedLifecyclePartialObject>()->GetPartial<FLifecyclePartial>().Subobject);

	CollectGarbage(RF_NoFlags);
}

// The partials are constructed before their owner, like members. The other lifecycle steps run as if they were a subclass of their owner:
// right after the owner on the way up and right before it on the way down. Partials of base classes run first on the way up and last on the way down
TEST_CASE("Partials Lifecycle Order", "[CoreUObject][Partials]")
{
	CollectGarbage(RF_NoFlags);
	GetDefault<ULifecyclePartialObject>();
	GetDefault<UDerivedLifecyclePartialObject>();
	TArray<FString>& Events = GetPartialLifecycleEvents();

	Events.Reset();
	ULifecyclePartialObject* Obj = NewObject<ULifecyclePartialObject>();
	CHECK(Events == TArray<FString>{ TEXT("Partial.Constructor"), TEXT("Owner.Constructor"), TEXT("Owner.PostInitProperties"), TEXT("Partial.PostInitProperties") });

	Events.Reset();
	Obj->SetFlags(RF_NeedPostLoad);
	Obj->ConditionalPostLoad();
	CHECK(Events == TArray<FString>{ TEXT("Owner.PostLoad"), TEXT("Partial.PostLoad") });

	Events.Reset();
	Obj->MarkAsGarbage();
	CollectGarbage(RF_NoFlags);
	CHECK(Events == TArray<FString>{ TEXT("Partial.BeginDestroy"), TEXT("Owner.BeginDestroy") });

	Events.Reset();
	UDerivedLifecyclePartialObject* DerivedObj = NewObject<UDerivedLifecyclePartialObject>();
	CHECK(Events == TArray<FString>{
		TEXT("Partial.Constructor"), TEXT("DerivedPartial.Constructor"), TEXT("Owner.Constructor"), TEXT("DerivedOwner.Constructor"),
		TEXT("Owner.PostInitProperties"), TEXT("Partial.PostInitProperties"), TEXT("DerivedPartial.PostInitProperties") });

	Events.Reset();
	DerivedObj->SetFlags(RF_NeedPostLoad);
	DerivedObj->ConditionalPostLoad();
	CHECK(Events == TArray<FString>{ TEXT("Owner.PostLoad"), TEXT("Partial.PostLoad"), TEXT("DerivedPartial.PostLoad") });

	Events.Reset();
	DerivedObj->MarkAsGarbage();
	CollectGarbage(RF_NoFlags);
	CHECK(Events == TArray<FString>{ TEXT("DerivedPartial.BeginDestroy"), TEXT("Partial.BeginDestroy"), TEXT("Owner.BeginDestroy") });
	Events.Empty();
}

// The owner forwards Serialize, PreSave, GetAssetRegistryTags and IsReadyForFinishDestroy to its partials through UE::CoreUObject::Partials, at the point it chooses and without naming them.
// Only the partials of the class it passes are called, an overriding partial in place of the one it overrides, and partials without the function are skipped
TEST_CASE("Partials Forwarded Serialize And PreSave", "[CoreUObject][Partials]")
{
	CollectGarbage(RF_NoFlags);
	GetDefault<UForwardingPartialObject>();
	GetDefault<UDerivedForwardingPartialObject>();
	TArray<FString>& Events = GetPartialLifecycleEvents();

	SECTION("Serialize calls the partials of the class in order of their names, not their layout, where the owner forwards")
	{
		UForwardingPartialObject* Obj = NewObject<UForwardingPartialObject>();
		// A's alignment lays it out after B, so the layout order differs from the name order
		REQUIRE((uint8*)&Obj->GetPartial<FForwardingPartialB>() < (uint8*)&Obj->GetPartial<FForwardingPartialA>());
		Obj->OwnerHead = 3;
		Obj->OwnerTail = 4;
		Obj->GetPartial<FForwardingPartialA>().Value = 11;
		Obj->GetPartial<FForwardingPartialB>().Value = 21;

		TArray<uint8> Bytes;
		Events.Reset();
		FObjectWriter Writer(Obj, Bytes);
		CHECK(Events == TArray<FString>{ TEXT("Owner.Serialize"), TEXT("PartialA.Serialize"), TEXT("PartialB.Serialize") });
		CHECK(Obj->PartialBytes == 2 * sizeof(int32));

		UForwardingPartialObject* Loaded = NewObject<UForwardingPartialObject>();
		FObjectReader Reader(Loaded, Bytes);
		CHECK(Loaded->OwnerHead == 3);
		CHECK(Loaded->GetPartial<FForwardingPartialA>().Value == 11);
		CHECK(Loaded->GetPartial<FForwardingPartialB>().Value == 21);
		CHECK(Loaded->OwnerTail == 4);
	}

	SECTION("PreSave passes the save context and skips the partial without PreSave")
	{
		UForwardingPartialObject* Obj = NewObject<UForwardingPartialObject>();
		FObjectSaveContextData SaveContextData;
		SaveContextData.SaveFlags = SAVE_KeepDirty;
		Events.Reset();
		Obj->PreSave(FObjectPreSaveContext(SaveContextData));
		CHECK(Events == TArray<FString>{ TEXT("Owner.PreSave"), TEXT("PartialA.PreSave") });
		CHECK(Obj->GetPartial<FForwardingPartialA>().PreSaveFlags == SAVE_KeepDirty);
	}

	SECTION("The forwarding of the base class calls the overriding partial, the subclass's forwarding calls its own partials")
	{
		UDerivedForwardingPartialObject* Obj = NewObject<UDerivedForwardingPartialObject>();
		Obj->GetPartial<FForwardingPartialA>().Value = 12;
		Obj->GetPartial<FForwardingPartialB>().Value = 22;
		Obj->GetPartial<FDerivedForwardingPartial>().Value = 32;

		TArray<uint8> Bytes;
		Events.Reset();
		FObjectWriter Writer(Obj, Bytes);
		CHECK(Events == TArray<FString>{ TEXT("Owner.Serialize"), TEXT("OverridingA.Serialize"), TEXT("PartialB.Serialize"),
			TEXT("DerivedOwner.Serialize"), TEXT("DerivedPartial.Serialize") });
		CHECK(Obj->PartialBytes == 2 * sizeof(int32));

		UDerivedForwardingPartialObject* Loaded = NewObject<UDerivedForwardingPartialObject>();
		FObjectReader Reader(Loaded, Bytes);
		CHECK(Loaded->GetPartial<FForwardingPartialA>().Value == 12);
		CHECK(Loaded->GetPartial<FForwardingPartialB>().Value == 22);
		CHECK(Loaded->GetPartial<FDerivedForwardingPartial>().Value == 32);

		FObjectSaveContextData SaveContextData;
		Events.Reset();
		Obj->PreSave(FObjectPreSaveContext(SaveContextData));
		CHECK(Events == TArray<FString>{ TEXT("Owner.PreSave"), TEXT("PartialA.PreSave") });
	}

	SECTION("GetAssetRegistryTags passes the tags context and skips the partial without GetAssetRegistryTags")
	{
		UForwardingPartialObject* Obj = NewObject<UForwardingPartialObject>();
		Obj->GetPartial<FForwardingPartialA>().Value = 13;
		FAssetRegistryTagsContextData TagsData(Obj);
		Events.Reset();
		Obj->GetAssetRegistryTags(FAssetRegistryTagsContext(TagsData));
		CHECK(Events == TArray<FString>{ TEXT("Owner.GetAssetRegistryTags"), TEXT("PartialA.GetAssetRegistryTags") });
		const UObject::FAssetRegistryTag* Tag = TagsData.Tags.Find(TEXT("PartialAValue"));
		REQUIRE(Tag != nullptr);
		CHECK(Tag->Value == TEXT("13"));
	}

	SECTION("IsReadyForFinishDestroy asks every partial and is true only when all of them are")
	{
		UForwardingPartialObject* Obj = NewObject<UForwardingPartialObject>();
		FForwardingPartialA& PartialA = Obj->GetPartial<FForwardingPartialA>();
		FForwardingPartialB& PartialB = Obj->GetPartial<FForwardingPartialB>();
		const TArray<FString> ExpectedEvents{ TEXT("Owner.IsReadyForFinishDestroy"), TEXT("PartialA.IsReadyForFinishDestroy"), TEXT("PartialB.IsReadyForFinishDestroy") };

		Events.Reset();
		CHECK(Obj->IsReadyForFinishDestroy());
		CHECK(Events == ExpectedEvents);

		// B is asked although A already said no
		PartialA.bReadyForFinishDestroy = false;
		Events.Reset();
		CHECK(!Obj->IsReadyForFinishDestroy());
		CHECK(Events == ExpectedEvents);

		PartialA.bReadyForFinishDestroy = true;
		PartialB.bReadyForFinishDestroy = false;
		CHECK(!Obj->IsReadyForFinishDestroy());

		// Ready again, so the garbage collector can finish destroying it
		PartialB.bReadyForFinishDestroy = true;
		CHECK(Obj->IsReadyForFinishDestroy());
	}

	SECTION("A class without partials, or whose partials don't declare the function, does nothing")
	{
		UInstancedPartialSubobject* NoPartials = NewObject<UInstancedPartialSubobject>();
		ULifecyclePartialObject* NoHooks = NewObject<ULifecyclePartialObject>();
		REQUIRE(!UInstancedPartialSubobject::StaticClass()->HasPartials());
		REQUIRE(ULifecyclePartialObject::StaticClass()->HasPartials());

		TArray<uint8> Bytes;
		FMemoryWriter Writer(Bytes);
		FObjectSaveContextData SaveContextData;
		Events.Reset();
		UE::CoreUObject::Partials::Serialize(*UInstancedPartialSubobject::StaticClass(), *NoPartials, Writer);
		UE::CoreUObject::Partials::PreSave(*UInstancedPartialSubobject::StaticClass(), *NoPartials, FObjectPreSaveContext(SaveContextData));
		UE::CoreUObject::Partials::Serialize(*ULifecyclePartialObject::StaticClass(), *NoHooks, Writer);
		UE::CoreUObject::Partials::PreSave(*ULifecyclePartialObject::StaticClass(), *NoHooks, FObjectPreSaveContext(SaveContextData));
		FAssetRegistryTagsContextData TagsData(NoHooks);
		UE::CoreUObject::Partials::GetAssetRegistryTags(*UInstancedPartialSubobject::StaticClass(), *NoPartials, FAssetRegistryTagsContext(TagsData));
		UE::CoreUObject::Partials::GetAssetRegistryTags(*ULifecyclePartialObject::StaticClass(), *NoHooks, FAssetRegistryTagsContext(TagsData));
		CHECK(UE::CoreUObject::Partials::IsReadyForFinishDestroy(*UInstancedPartialSubobject::StaticClass(), *NoPartials));
		CHECK(UE::CoreUObject::Partials::IsReadyForFinishDestroy(*ULifecyclePartialObject::StaticClass(), *NoHooks));
		CHECK(Bytes.IsEmpty());
		CHECK(TagsData.Tags.IsEmpty());
		CHECK(Events.IsEmpty());

		// The base class's forwarding doesn't reach the partial of the subclass
		UDerivedForwardingPartialObject* Derived = NewObject<UDerivedForwardingPartialObject>();
		Events.Reset();
		UE::CoreUObject::Partials::Serialize(*UForwardingPartialObject::StaticClass(), *Derived, Writer);
		CHECK(Events == TArray<FString>{ TEXT("OverridingA.Serialize"), TEXT("PartialB.Serialize") });
		CHECK(Bytes.Num() == 2 * sizeof(int32));
	}

	// Collecting asks the forwarding objects IsReadyForFinishDestroy, which adds events
	CollectGarbage(RF_NoFlags);
	Events.Empty();
}

// Members of partials are registered on the owner class, so the rules UHT applies to the members of a const class apply to them too
TEST_CASE("Partials Const Owner", "[CoreUObject][Partials][UHT]")
{
	UClass* Class = UConstPartialOwnerObject::StaticClass();
	UClass* DerivedClass = UDerivedConstPartialOwnerObject::StaticClass();
	REQUIRE(Class->HasAnyClassFlags(CLASS_Const));
	REQUIRE(DerivedClass->HasAnyClassFlags(CLASS_Const));

	SECTION("Partial properties get the same flags as the properties of the owner")
	{
		FProperty* OwnerProperty = Class->FindPropertyByName(TEXT("OwnerValue"));
		FProperty* PartialProperty = Class->FindPropertyByName(TEXT("PartialValue"));
		FProperty* DerivedPartialProperty = DerivedClass->FindPropertyByName(TEXT("DerivedPartialValue"));
		REQUIRE(OwnerProperty != nullptr);
		REQUIRE(PartialProperty != nullptr);
		REQUIRE(DerivedPartialProperty != nullptr);

		CHECK(OwnerProperty->HasAllPropertyFlags(CPF_BlueprintVisible | CPF_BlueprintReadOnly));
		CHECK(PartialProperty->GetPropertyFlags() == OwnerProperty->GetPropertyFlags());
		CHECK(DerivedPartialProperty->GetPropertyFlags() == OwnerProperty->GetPropertyFlags());
	}

	SECTION("Partial functions get the same flags as the functions of the owner")
	{
		UFunction* OwnerFunc = Class->FindFunctionByName(TEXT("SetOwnerValue"));
		UFunction* PartialFunc = Class->FindFunctionByName(TEXT("SetPartialValue"));
		UFunction* DerivedPartialFunc = DerivedClass->FindFunctionByName(TEXT("SetDerivedPartialValue"));
		REQUIRE(OwnerFunc != nullptr);
		REQUIRE(PartialFunc != nullptr);
		REQUIRE(DerivedPartialFunc != nullptr);

		CHECK(OwnerFunc->HasAllFunctionFlags(FUNC_BlueprintCallable | FUNC_Const));
		CHECK(PartialFunc->FunctionFlags == OwnerFunc->FunctionFlags);
		CHECK(DerivedPartialFunc->FunctionFlags == OwnerFunc->FunctionFlags);
	}

	SECTION("Partial functions of a const owner still work via ProcessEvent")
	{
		UConstPartialOwnerObject* Obj = NewObject<UConstPartialOwnerObject>();
		struct { int32 NewValue; } Params{ 42 };
		Obj->ProcessEvent(Class->FindFunctionByName(TEXT("SetPartialValue")), &Params);
		CHECK(Obj->GetPartial<FConstOwnerPartial>().PartialValue == 42);
	}
}

// Partial properties are registered on the owner class, so the container of a reflected access is the owner object.
// The accessors are members of the partial.
TEST_CASE("Partials NativeAccessors", "[CoreUObject][Partials][UHT]")
{
	UClass* Class = UTestPartialObject::StaticClass();
	FProperty* ValueProperty = Class->FindPropertyByName("AccessorValue");
	FProperty* ObjectProperty = Class->FindPropertyByName("AccessorObject");
	FProperty* PlainProperty = Class->FindPropertyByName("PlainValue");
	REQUIRE(ValueProperty != nullptr);
	REQUIRE(ObjectProperty != nullptr);
	REQUIRE(PlainProperty != nullptr);

	SECTION("Only properties asking for accessors have them")
	{
		CHECK(ValueProperty->HasSetter());
		CHECK(ValueProperty->HasGetter());
		CHECK(ObjectProperty->HasSetter());
		CHECK(ObjectProperty->HasGetter());
		CHECK(!PlainProperty->HasSetter());
		CHECK(!PlainProperty->HasGetter());
	}

	SECTION("Reflected write goes through the setter")
	{
		UTestPartialObject* Obj = NewObject<UTestPartialObject>();
		FTestAccessorPartial& Partial = Obj->GetPartial<FTestAccessorPartial>();

		int32 NewValue = 77;
		ValueProperty->SetValue_InContainer(Obj, &NewValue);
		CHECK(Partial.SetterCalls == 1);
		CHECK(Partial.GetRawValue() == 77);
		CHECK(Obj->NativeValue == 77);

		TObjectPtr<UObject> NewObjectValue = Obj;
		ObjectProperty->SetValue_InContainer(Obj, &NewObjectValue);
		CHECK(Partial.SetterCalls == 2);
		CHECK(Partial.GetRawObject() == Obj);
	}

	SECTION("Reflected read goes through the getter")
	{
		UTestPartialObject* Obj = NewObject<UTestPartialObject>();
		FTestAccessorPartial& Partial = Obj->GetPartial<FTestAccessorPartial>();

		int32 ReadValue = 0;
		ValueProperty->GetValue_InContainer(Obj, &ReadValue);
		CHECK(Partial.GetterCalls == 1);
		CHECK(ReadValue == 5);

		TObjectPtr<UObject> ReadObject = Obj;
		ObjectProperty->GetValue_InContainer(Obj, &ReadObject);
		CHECK(Partial.GetterCalls == 2);
		CHECK(ReadObject == nullptr);

		FProperty* DescProperty = Class->FindPropertyByName("Desc");
		REQUIRE(DescProperty != nullptr);
		FString ReadDesc;
		DescProperty->GetValue_InContainer(Obj, &ReadDesc);
		CHECK(Partial.GetterCalls == 3);
		CHECK(ReadDesc == "Partial");
	}

	SECTION("Accessors work on an object of a derived class")
	{
		UDerivedTestPartialObject* Obj = NewObject<UDerivedTestPartialObject>();
		FTestAccessorPartial& Partial = Obj->GetPartial<FTestAccessorPartial>();

		int32 NewValue = 11;
		ValueProperty->SetValue_InContainer(Obj, &NewValue);
		int32 ReadValue = 0;
		ValueProperty->GetValue_InContainer(Obj, &ReadValue);
		CHECK(Partial.SetterCalls == 1);
		CHECK(Partial.GetterCalls == 1);
		CHECK(ReadValue == 11);
	}
}

// Partials create their default subobjects in CreateDefaultSubobjects, which runs once all the owner's constructors have run and before
// the owner is initialized from its archetype. The subobjects are default subobjects like the ones the owner's constructor creates
TEST_CASE("Partials CreateDefaultSubobjects", "[CoreUObject][Partials]")
{
	CollectGarbage(RF_NoFlags);
	GetDefault<UPartialHookSubobject>();
	GetDefault<UPartialHookSubobjectSubclass>();
	GetDefault<UPartialDefaultSubobject>();
	TArray<FString>& Events = GetPartialLifecycleEvents();

	SECTION("The CDO and instances have the subobject, and the instance's archetype is the CDO's")
	{
		USubobjectHookObject* CDO = GetMutableDefault<USubobjectHookObject>();
		UPartialHookSubobject* CDOSubobject = CDO->GetPartial<FSubobjectHookPartial>().Subobject;
		REQUIRE(CDOSubobject != nullptr);
		CHECK(CDOSubobject->GetOuter() == CDO);
		CHECK(CDOSubobject->GetFName() == TEXT("HookSubobject"));
		CHECK(CDOSubobject->GetClass() == UPartialHookSubobject::StaticClass());
		CHECK(CDOSubobject->HasAnyFlags(RF_DefaultSubObject));
		CHECK(CDO->GetDefaultSubobjectByName(TEXT("HookSubobject")) == CDOSubobject);
		CHECK(!CDO->bPartialSubobjectInConstructor);

		USubobjectHookObject* Obj = NewObject<USubobjectHookObject>();
		UPartialHookSubobject* Subobject = Obj->GetPartial<FSubobjectHookPartial>().Subobject;
		REQUIRE(Subobject != nullptr);
		CHECK(Subobject != CDOSubobject);
		CHECK(Subobject->GetOuter() == Obj);
		CHECK(Subobject->GetFName() == TEXT("HookSubobject"));
		CHECK(Subobject->IsDefaultSubobject());
		CHECK(Subobject->GetArchetype() == CDOSubobject);
		CHECK(Obj->GetDefaultSubobjectByName(TEXT("HookSubobject")) == Subobject);
		CHECK(!Obj->bPartialSubobjectInConstructor);

		// The subobject is only referenced from the partial
		TWeakObjectPtr<UPartialHookSubobject> WeakSubobject = Subobject;
		Obj->AddToRoot();
		CollectGarbage(RF_NoFlags);
		CHECK(WeakSubobject.IsValid());
		Obj->RemoveFromRoot();
	}

	SECTION("The subobject's PostInitProperties sees what the most derived constructor of the owner wrote")
	{
		const UPartialHookSubobject* Subobject = NewObject<USubobjectHookObject>()->GetPartial<FSubobjectHookPartial>().Subobject;
		REQUIRE(Subobject != nullptr);
		CHECK(Subobject->SeenOwnerCtorValue == 7);
		const UPartialHookSubobject* CDOSubobject = GetDefault<UDerivedSubobjectHookObject>()->GetPartial<FSubobjectHookPartial>().Subobject;
		REQUIRE(CDOSubobject != nullptr);
		CHECK(CDOSubobject->SeenOwnerCtorValue == 8);
		UDerivedSubobjectHookObject* Derived = NewObject<UDerivedSubobjectHookObject>();
		REQUIRE(Derived->GetPartial<FSubobjectHookPartial>().Subobject != nullptr);
		CHECK(Derived->GetPartial<FSubobjectHookPartial>().Subobject->SeenOwnerCtorValue == 8);
		REQUIRE(Derived->GetPartial<FDerivedSubobjectHookPartial>().DerivedSubobject != nullptr);
		CHECK(Derived->GetPartial<FDerivedSubobjectHookPartial>().DerivedSubobject->SeenOwnerCtorValue == 8);
	}

	SECTION("The owner's constructors run first, then the partials base first, an overriding partial in place of the one it overrides")
	{
		GetDefault<UDerivedSubobjectHookObject>();
		Events.Reset();
		NewObject<UDerivedSubobjectHookObject>();
		CHECK(Events == TArray<FString>{ TEXT("HookOwner.Constructor"), TEXT("DerivedHookOwner.Constructor"),
			TEXT("OverridingHookPartial.CreateDefaultSubobjects"), TEXT("HookPartial.CreateDefaultSubobjects"), TEXT("HookSubobject.PostInitProperties"),
			TEXT("DerivedHookPartial.CreateDefaultSubobjects"), TEXT("DerivedHookSubobject.PostInitProperties") });
	}

	SECTION("A subclass of the owner can tell the partial not to create its subobject, or to create a subclass")
	{
		CHECK(GetDefault<UNoSubobjectHookObject>()->GetPartial<FSubobjectHookPartial>().Subobject == nullptr);
		CHECK(NewObject<UNoSubobjectHookObject>()->GetPartial<FSubobjectHookPartial>().Subobject == nullptr);

		UPartialHookSubobject* Subobject = NewObject<USubclassSubobjectHookObject>()->GetPartial<FSubobjectHookPartial>().Subobject;
		REQUIRE(Subobject != nullptr);
		CHECK(Subobject->GetClass() == UPartialHookSubobjectSubclass::StaticClass());
		CHECK(Subobject->GetFName() == TEXT("HookSubobject"));
	}

	SECTION("An object made from a template other than the CDO creates its subobject from the template's, like the owner's subobjects")
	{
		USubobjectHookObject* Template = NewObject<USubobjectHookObject>();
		UPartialHookSubobject* TemplateSubobject = Template->GetPartial<FSubobjectHookPartial>().Subobject;
		REQUIRE(TemplateSubobject != nullptr);
		REQUIRE(Template->OwnerSubobject != nullptr);
		TemplateSubobject->SubobjectValue = 42;
		Template->OwnerSubobject->SubobjectValue = 42;

		USubobjectHookObject* Obj = NewObject<USubobjectHookObject>(GetTransientPackage(), NAME_None, RF_NoFlags, Template);
		UPartialHookSubobject* Created = FindObjectFast<UPartialHookSubobject>(Obj, TEXT("HookSubobject"));
		UPartialDefaultSubobject* OwnerCreated = FindObjectFast<UPartialDefaultSubobject>(Obj, TEXT("HookOwnerSubobject"));
		REQUIRE(Created != nullptr);
		REQUIRE(OwnerCreated != nullptr);
		// The template's subobject is the one copied from, like for the owner's subobject. GetArchetype() doesn't name it: the archetype
		// of an object is found from its outer's class default object, not from the template it was made from
		CHECK(Created->SubobjectValue == 42);
		CHECK(OwnerCreated->SubobjectValue == 42);
		CHECK((Created->GetArchetype() == TemplateSubobject) == (OwnerCreated->GetArchetype() == Template->OwnerSubobject));

		// The partial's reference is treated like the owner's
		const UPartialHookSubobject* Subobject = Obj->GetPartial<FSubobjectHookPartial>().Subobject;
		REQUIRE(Subobject != nullptr);
		REQUIRE(Obj->OwnerSubobject != nullptr);
		CHECK((Subobject == TemplateSubobject) == (Obj->OwnerSubobject == Template->OwnerSubobject));
		CHECK((Subobject == Created) == (Obj->OwnerSubobject == FindObjectFast<UPartialDefaultSubobject>(Obj, TEXT("HookOwnerSubobject"))));

		// The CDO's subobject is unchanged
		const UPartialHookSubobject* CDOSubobject = GetDefault<USubobjectHookObject>()->GetPartial<FSubobjectHookPartial>().Subobject;
		REQUIRE(CDOSubobject != nullptr);
		CHECK(CDOSubobject->SubobjectValue == 5);
	}

	SECTION("The subobject is found by its outer and name, which loading binds its export with, and its data round trips")
	{
		UPartialHookSubobject* SavedSubobject = NewObject<USubobjectHookObject>()->GetPartial<FSubobjectHookPartial>().Subobject;
		REQUIRE(SavedSubobject != nullptr);
		SavedSubobject->SubobjectValue = 44;
		TArray<uint8> Bytes;
		FObjectWriter Writer(SavedSubobject, Bytes);

		USubobjectHookObject* Loaded = NewObject<USubobjectHookObject>();
		UPartialHookSubobject* LoadedSubobject = Loaded->GetPartial<FSubobjectHookPartial>().Subobject;
		REQUIRE(LoadedSubobject != nullptr);
		CHECK(StaticFindObjectFast(UPartialHookSubobject::StaticClass(), Loaded, TEXT("HookSubobject")) == LoadedSubobject);
		FObjectReader Reader(LoadedSubobject, Bytes);
		CHECK(LoadedSubobject->SubobjectValue == 44);
	}

	CollectGarbage(RF_NoFlags);
	Events.Empty();
}

// DuplicateObject gives the duplicate one partial subobject of the same name with the values copied
TEST_CASE("Partials CreateDefaultSubobjects DuplicateObject", "[CoreUObject][Partials]")
{
	// DuplicateObject uses UPS
	if (!CanUseUnversionedPropertySerialization(nullptr))
	{
		SKIP("This target has unversioned property serialization off.");
	}

	CollectGarbage(RF_NoFlags);
	GetDefault<UPartialHookSubobject>();

	USubobjectHookObject* Obj = NewObject<USubobjectHookObject>();
	UPartialHookSubobject* Subobject = Obj->GetPartial<FSubobjectHookPartial>().Subobject;
	REQUIRE(Subobject != nullptr);
	Subobject->SubobjectValue = 43;

	USubobjectHookObject* Duplicate = DuplicateObject(Obj, GetTransientPackage());
	UPartialHookSubobject* DuplicateSubobject = Duplicate->GetPartial<FSubobjectHookPartial>().Subobject;
	REQUIRE(DuplicateSubobject != nullptr);
	CHECK(DuplicateSubobject != Subobject);
	CHECK(DuplicateSubobject->GetOuter() == Duplicate);
	CHECK(DuplicateSubobject->GetFName() == TEXT("HookSubobject"));
	CHECK(DuplicateSubobject->SubobjectValue == 43);

	TArray<UObject*> Inners;
	GetObjectsWithOuter(Duplicate, Inners, EGetObjectsFlags::None);
	CHECK(Algo::CountIf(Inners, [](const UObject* Inner) { return Inner->IsA<UPartialHookSubobject>(); }) == 1);

	CollectGarbage(RF_NoFlags);
}

// A partial in another module than its owner creates a default subobject of a class the owner's module can't name. The owner's CDO is
// built once the partial is linked, so the CDO has the subobject too
TEST_CASE("Partials CreateDefaultSubobjects CrossModule", "[CoreUObject][Partials]")
{
	CollectGarbage(RF_NoFlags);

	UCrossModulePartialOwnerObject* CDO = GetMutableDefault<UCrossModulePartialOwnerObject>();
	UPartialDefaultSubobject* CDOSubobject = CDO->GetPartial<FCrossModuleSubobjectPartial>().CrossModuleSubobject;
	REQUIRE(CDOSubobject != nullptr);
	CHECK(CDOSubobject->GetOuter() == CDO);
	CHECK(CDO->GetDefaultSubobjectByName(TEXT("CrossModuleSubobject")) == CDOSubobject);

	UCrossModulePartialOwnerObject* Obj = NewObject<UCrossModulePartialOwnerObject>();
	UPartialDefaultSubobject* Subobject = Obj->GetPartial<FCrossModuleSubobjectPartial>().CrossModuleSubobject;
	REQUIRE(Subobject != nullptr);
	CHECK(Subobject->GetOuter() == Obj);
	CHECK(Subobject->GetArchetype() == CDOSubobject);

	// The subclass in this module inherits the partial
	UCrossModuleDerivedPartialOwnerObject* Derived = NewObject<UCrossModuleDerivedPartialOwnerObject>();
	UPartialDefaultSubobject* DerivedSubobject = Derived->GetPartial<FCrossModuleSubobjectPartial>().CrossModuleSubobject;
	REQUIRE(DerivedSubobject != nullptr);
	CHECK(DerivedSubobject->GetOuter() == Derived);
	CHECK(DerivedSubobject->GetArchetype() == GetMutableDefault<UCrossModuleDerivedPartialOwnerObject>()->GetDefaultSubobjectByName(TEXT("CrossModuleSubobject")));

	CollectGarbage(RF_NoFlags);
}
