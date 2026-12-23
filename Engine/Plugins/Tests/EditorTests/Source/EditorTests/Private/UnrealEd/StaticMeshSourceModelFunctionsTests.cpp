// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshSourceData.h"
#include "Misc/AutomationTest.h"
#include "StaticMeshDescription.h"
#include "StaticMeshEditorData.h"
#include "UObject/Package.h"
#include "UObject/UnrealType.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

namespace UE::Private::StaticMeshSourceModelFunctionsTest
{

// Calls the UFunction the way a Blueprint call node and Python do: by its parameters, through ProcessEvent.
struct FCall
{
	explicit FCall(UFunction* InFunction)
		: Function(InFunction)
	{
		Parms.SetNumZeroed(Function->ParmsSize);
		Function->InitializeStruct(Parms.GetData());
	}

	~FCall()
	{
		Function->DestroyStruct(Parms.GetData());
	}

	template <typename PropertyType, typename ValueType>
	void Set(const TCHAR* Name, const ValueType& Value)
	{
		CastFieldChecked<PropertyType>(Function->FindPropertyByName(Name))->SetPropertyValue_InContainer(Parms.GetData(), Value);
	}

	UObject* GetReturnObject() const
	{
		return CastFieldChecked<FObjectProperty>(Function->GetReturnProperty())->GetObjectPropertyValue_InContainer(Parms.GetData());
	}

	void Run(UObject* Object)
	{
		Object->ProcessEvent(Function, Parms.GetData());
	}

	UFunction* Function;
	TArray<uint8> Parms;
};

} // namespace UE::Private::StaticMeshSourceModelFunctionsTest

/**
 * The Blueprint and script functions of UStaticMesh that Engine partials declare: SetNumSourceModels (editor-only) and
 * GetStaticMeshDescription (in games too). Each is a function of UStaticMesh under its name, so Blueprint call nodes and Python find it
 * on the class; it keeps its editor-only flag, so Blueprints that games run can't call SetNumSourceModels and can call
 * GetStaticMeshDescription; and calling it through ProcessEvent runs the UStaticMesh member of the same name.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshSourceModelFunctionsTest, "Editor.Meshes.StaticMesh.SourceModelFunctions", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshSourceModelFunctionsTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshSourceModelFunctionsTest;

	UClass* Class = UStaticMesh::StaticClass();
	const struct
	{
		const TCHAR* Name;
		bool bEditorOnly;
	} Expected[] =
	{
		{ TEXT("SetNumSourceModels"), true },
		{ TEXT("GetStaticMeshDescription"), false },
	};
	for (const auto& Entry : Expected)
	{
		const UFunction* Function = Class->FindFunctionByName(Entry.Name);
		if (!TestNotNull(FString::Printf(TEXT("UStaticMesh has the function %s"), Entry.Name), Function))
		{
			continue;
		}
		TestTrue(FString::Printf(TEXT("%s belongs to UStaticMesh"), Entry.Name), Function->GetOuter() == Class);
		TestTrue(FString::Printf(TEXT("%s is a native Blueprint-callable function"), Entry.Name), Function->HasAllFunctionFlags(FUNC_Native | FUNC_BlueprintCallable | FUNC_Public));
		TestEqual(FString::Printf(TEXT("%s is editor-only as expected"), Entry.Name), Function->HasAnyFunctionFlags(FUNC_EditorOnly), Entry.bEditorOnly);

		// Python and the Blueprint action menu list the functions of a class by iterating its fields
		bool bListed = false;
		for (TFieldIterator<UFunction> It(Class, EFieldIteratorFlags::ExcludeSuper); It; ++It)
		{
			bListed |= *It == Function;
		}
		TestTrue(FString::Printf(TEXT("Iterating the functions of UStaticMesh lists %s"), Entry.Name), bListed);
	}

	UFunction* SetNumSourceModels = Class->FindFunctionByName(TEXT("SetNumSourceModels"));
	UFunction* GetStaticMeshDescription = Class->FindFunctionByName(TEXT("GetStaticMeshDescription"));
	UTEST_TRUE(TEXT("Both functions are there to call"), SetNumSourceModels && GetStaticMeshDescription);

	UStaticMesh* Mesh = NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient);

	FCall Grow(SetNumSourceModels);
	Grow.Set<FIntProperty>(TEXT("Num"), 3);
	Grow.Run(Mesh);
	UTEST_EQUAL(TEXT("Calling SetNumSourceModels with 3 gives the mesh three source models"), Mesh->GetPartial<FStaticMeshEditorData>().GetNumSourceModels(), 3);
	UTEST_EQUAL(TEXT("A source model it adds is reduced from LOD 0"), Mesh->GetPartial<FStaticMeshEditorData>().GetSourceModel(2).ReductionSettings.BaseLODModel, 0);

	FCall Shrink(SetNumSourceModels);
	Shrink.Set<FIntProperty>(TEXT("Num"), 1);
	Shrink.Run(Mesh);
	UTEST_EQUAL(TEXT("Calling SetNumSourceModels with 1 removes the others"), Mesh->GetPartial<FStaticMeshEditorData>().GetNumSourceModels(), 1);

	UStaticMeshDescription* StaticMeshDescription = UStaticMesh::CreateStaticMeshDescription();
	const FPolygonGroupID PolygonGroupID = StaticMeshDescription->CreatePolygonGroup();
	FPolygonID PolygonIDs[6];
	StaticMeshDescription->CreateCube(FVector::ZeroVector, FVector(50.0), PolygonGroupID,
		PolygonIDs[0], PolygonIDs[1], PolygonIDs[2], PolygonIDs[3], PolygonIDs[4], PolygonIDs[5]);
	*Mesh->GetPartial<FStaticMeshEditorData>().CreateMeshDescription(0) = StaticMeshDescription->GetMeshDescription();
	UStaticMesh::FCommitMeshDescriptionParams CommitParams;
	CommitParams.bMarkPackageDirty = false;
	Mesh->GetPartial<FStaticMeshEditorData>().CommitMeshDescription(0, CommitParams);

	FCall Get(GetStaticMeshDescription);
	Get.Set<FIntProperty>(TEXT("LODIndex"), 0);
	Get.Run(Mesh);
	const UStaticMeshDescription* Result = Cast<UStaticMeshDescription>(Get.GetReturnObject());
	UTEST_NOT_NULL(TEXT("Calling GetStaticMeshDescription for LOD 0 returns a description"), Result);
	UTEST_TRUE(TEXT("It is the description the source model caches"), Result == Mesh->GetPartial<FStaticMeshEditorData>().GetSourceModel(0).GetCachedStaticMeshDescription());
	UTEST_EQUAL(TEXT("It has the cube's six polygons"), Result->GetMeshDescription().Polygons().Num(), 6);

	// A non-null return value before the call shows that the call wrote the null
	FCall GetPastEnd(GetStaticMeshDescription);
	GetPastEnd.Set<FIntProperty>(TEXT("LODIndex"), 1);
	GetPastEnd.Set<FObjectProperty>(TEXT("ReturnValue"), Mesh);
	GetPastEnd.Run(Mesh);
	UTEST_NULL(TEXT("Calling it for a LOD the mesh doesn't have returns null"), GetPastEnd.GetReturnObject());

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
