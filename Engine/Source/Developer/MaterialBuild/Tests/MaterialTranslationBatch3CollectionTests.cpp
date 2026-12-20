// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The texture array, parameter collection and texture collection expressions that moved from Engine to MaterialBuild, which a
// cooker without Engine loads and translates. Each case translates a material with the new translator and reads what the
// expression emits or reports.

#if WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR

#include "Engine/TextureCollection.h"
#include "MaterialTranslationTestHelpers.h"
#include "Materials/MaterialExpressionCollectionParameter.h"
#include "Materials/MaterialExpressionCollectionTransform.h"
#include "Materials/MaterialExpressionConstant3Vector.h"
#include "Materials/MaterialExpressionTextureCollection.h"
#include "Materials/MaterialExpressionTextureCollectionParameter.h"
#include "Materials/MaterialExpressionTextureObjectFromCollection.h"
#include "Materials/MaterialExpressionTextureSampleParameter2DArray.h"
#include "Materials/MaterialExpressionTextureSampleParameterCubeArray.h"
#include "Materials/MaterialParameterCollection.h"
#include "TestHarness.h"
#include "UObject/Package.h"

namespace UE::MaterialBuild::Tests::Translation
{

namespace
{
	FString B3CCaption(UMaterialExpression* Expression)
	{
		TArray<FString> Captions;
		Expression->GetCaption(Captions);
		return FString::Join(Captions, TEXT("|"));
	}

	// A collection with a scalar and a vector parameter, and the vectors of a matrix after them.
	TStrongObjectPtr<UMaterialParameterCollection> B3CNewCollection(int32 NumMatrixVectors)
	{
		TStrongObjectPtr<UMaterialParameterCollection> Collection(NewObject<UMaterialParameterCollection>(GetTransientPackage(), NAME_None, RF_Transient));
		FCollectionScalarParameter& Wetness = Collection->ScalarParameters.AddDefaulted_GetRef();
		Wetness.ParameterName = TEXT("Wetness");
		Wetness.DefaultValue = 0.5f;
		for (int32 Index = 0; Index < NumMatrixVectors; ++Index)
		{
			FCollectionVectorParameter& Row = Collection->VectorParameters.AddDefaulted_GetRef();
			Row.ParameterName = *FString::Printf(TEXT("Row%d"), Index);
		}
		return Collection;
	}

	// The statement that assigns the roughness, without the indentation.
	FString B3CRoughness(const FString& Source)
	{
		TArray<FString> Lines;
		Source.ParseIntoArrayLines(Lines);
		for (const FString& Line : Lines)
		{
			if (Line.TrimStart().StartsWith(TEXT("PixelMaterialInputs.Roughness = "), ESearchCase::CaseSensitive))
			{
				return Line.TrimStartAndEnd();
			}
		}
		return FString();
	}
}

// Saved materials and config name the classes and the enums by their /Script/Engine paths.
TEST_CASE("MaterialBuild::Batch3CollectionExpressions::The classes and enums keep their Engine paths", "[MaterialBuild][Batch3CollectionExpressions]")
{
	CHECK(UMaterialExpressionTextureSampleParameter2DArray::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionTextureSampleParameter2DArray"));
	CHECK(UMaterialExpressionTextureSampleParameterCubeArray::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionTextureSampleParameterCubeArray"));
	CHECK(UMaterialExpressionCollectionParameter::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionCollectionParameter"));
	CHECK(UMaterialExpressionCollectionTransform::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionCollectionTransform"));
	CHECK(UMaterialExpressionTextureCollection::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionTextureCollection"));
	CHECK(UMaterialExpressionTextureCollectionParameter::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionTextureCollectionParameter"));
	CHECK(UMaterialExpressionTextureObjectFromCollection::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionTextureObjectFromCollection"));

	const UEnum* TransformType = StaticEnum<EParameterCollectionTransformType>();
	REQUIRE(TransformType != nullptr);
	CHECK(TransformType->GetPathName() == TEXT("/Script/Engine.EParameterCollectionTransformType"));
	CHECK(TransformType->GetIndexByName(TEXT("EParameterCollectionTransformType::Position")) == 0);
	CHECK(TransformType->GetIndexByName(TEXT("EParameterCollectionTransformType::Vector")) == 1);
	CHECK(TransformType->GetIndexByName(TEXT("EParameterCollectionTransformType::Projection")) == 2);
	CHECK(TransformType->GetIndexByName(TEXT("EParameterCollectionTransformType::LocalToWorld")) == 3);
	CHECK(TransformType->GetIndexByName(TEXT("EParameterCollectionTransformType::WorldToLocal")) == 4);

	const UEnum* MemberType = StaticEnum<ETextureCollectionMemberType>();
	REQUIRE(MemberType != nullptr);
	CHECK(MemberType->GetPathName() == TEXT("/Script/Engine.ETextureCollectionMemberType"));
	CHECK(MemberType->GetIndexByName(TEXT("ETextureCollectionMemberType::Texture2D")) == 0);
	CHECK(MemberType->GetIndexByName(TEXT("ETextureCollectionMemberType::TextureVolume")) == 4);
}

TEST_CASE("MaterialBuild::Batch3CollectionExpressions::The editor captions of the texture arrays", "[MaterialBuild][Batch3CollectionExpressions]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();

	UMaterialExpressionTextureSampleParameter2DArray* Array2D = AddExpression<UMaterialExpressionTextureSampleParameter2DArray>(*Material);
	Array2D->ParameterName = TEXT("Layers");
	CHECK(B3CCaption(Array2D) == TEXT("Param2DArray|'Layers'"));
	CHECK(FString(Array2D->GetRequirements()) == TEXT("Requires Texture2DArray"));

	UMaterialExpressionTextureSampleParameterCubeArray* ArrayCube = AddExpression<UMaterialExpressionTextureSampleParameterCubeArray>(*Material);
	ArrayCube->ParameterName = TEXT("Probes");
	CHECK(B3CCaption(ArrayCube) == TEXT("ParamCubeArray|'Probes'"));
	CHECK(FString(ArrayCube->GetRequirements()) == TEXT("Requires TextureCubeArray"));

	// Without a texture, or with the wrong kind, the texture is not valid for an array parameter.
	FString Message;
	CHECK_FALSE(Array2D->TextureIsValid(nullptr, Message));
	CHECK(Message == TEXT("Found NULL, requires Texture2DArray"));
	CHECK_FALSE(ArrayCube->TextureIsValid(nullptr, Message));
	CHECK(Message == TEXT("Found NULL, requires TextureCubeArray"));

	// The array parameter is allowed where Engine is not loaded to turn the creation of texture arrays off.
	CHECK(Array2D->IsAllowedIn(Material.Get()));
}

TEST_CASE("MaterialBuild::Batch3CollectionExpressions::The parameter collection expressions", "[MaterialBuild][Batch3CollectionExpressions]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();

	UMaterialExpressionCollectionParameter* Parameter = AddExpression<UMaterialExpressionCollectionParameter>(*Material);
	CHECK_FALSE(Parameter->bCollapsed);
	CHECK(Parameter->SortPriority == 32);
	CHECK(B3CCaption(Parameter) == TEXT("Collection Param|Unspecified"));

	UMaterialExpressionCollectionTransform* Transform = AddExpression<UMaterialExpressionCollectionTransform>(*Material);
	CHECK_FALSE(Transform->bCollapsed);
	CHECK(Transform->bHidePreviewWindow);
	CHECK(B3CCaption(Transform) == TEXT("(Needs collection) Collection Transform|Unspecified"));

	const TStrongObjectPtr<UMaterialParameterCollection> Collection = B3CNewCollection(5);
	const FCollectionScalarParameter& Wetness = Collection->ScalarParameters[0];
	const FCollectionVectorParameter& Row0 = Collection->VectorParameters[0];

	// The caption tells the type of the parameter the collection has under the id.
	Parameter->Collection = Collection.Get();
	Parameter->ParameterName = Wetness.ParameterName;
	Parameter->ParameterId = Wetness.Id;
	CHECK(B3CCaption(Parameter) == TEXT("(float1) Collection Param|") + Collection->GetName() + TEXT("|'Wetness'"));
	Parameter->ParameterName = Row0.ParameterName;
	Parameter->ParameterId = Row0.Id;
	CHECK(B3CCaption(Parameter) == TEXT("(float4) Collection Param|") + Collection->GetName() + TEXT("|'Row0'"));

	// The parameter metadata carries the collection, and the search matches the names.
	FMaterialParameterMetadata Metadata;
	CHECK(Parameter->GetParameterValue(Metadata));
	CHECK(Metadata.Value.Type == EMaterialParameterType::ParameterCollection);
	CHECK(Metadata.SortPriority == 32);
	CHECK(Parameter->MatchesSearchQuery(TEXT("Row0")));
	CHECK(Parameter->MatchesSearchQuery(*Collection->GetName()));
	CHECK_FALSE(Parameter->MatchesSearchQuery(TEXT("NoSuchName")));
	CHECK(Parameter->HasAParameterName());

	// The transform captions follow how many vectors the collection has after the parameter, and the type.
	Transform->Collection = Collection.Get();
	Transform->ParameterName = Row0.ParameterName;
	Transform->ParameterId = Row0.Id;
	Transform->TransformType = EParameterCollectionTransformType::Position;
	CHECK(B3CCaption(Transform) == TEXT("(Position) Collection Transform|") + Collection->GetName() + TEXT("|'Row0'"));
	Transform->TransformType = EParameterCollectionTransformType::Projection;
	CHECK(B3CCaption(Transform).StartsWith(TEXT("(Projection) ")));
	Transform->TransformType = EParameterCollectionTransformType::Vector;
	CHECK(B3CCaption(Transform).StartsWith(TEXT("(Vector) ")));
	Transform->TransformType = EParameterCollectionTransformType::LocalToWorld;
	CHECK(B3CCaption(Transform).StartsWith(TEXT("(Local to World) ")));
	Transform->TransformType = EParameterCollectionTransformType::WorldToLocal;
	CHECK(B3CCaption(Transform).StartsWith(TEXT("(World to Local) ")));
	Transform->ParameterName = Wetness.ParameterName;
	Transform->ParameterId = Wetness.Id;
	CHECK(B3CCaption(Transform).StartsWith(TEXT("(Needs vector type) ")));
}

TEST_CASE("MaterialBuild::Batch3CollectionExpressions::The texture collection expressions", "[MaterialBuild][Batch3CollectionExpressions]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();

	UMaterialExpressionTextureCollection* Collection = AddExpression<UMaterialExpressionTextureCollection>(*Material);
	CHECK(B3CCaption(Collection) == TEXT("Texture Collection"));
	REQUIRE(Collection->Outputs.Num() == 2);
	CHECK(Collection->Outputs[0].OutputName == FName(TEXT("TextureCollection")));
	CHECK(Collection->Outputs[1].OutputName == FName(TEXT("TextureCount")));
	CHECK(Collection->bShowOutputNameOnPin);
	CHECK(Collection->GetOutputValueType(0) == MCT_TextureCollection);
	CHECK(Collection->GetOutputValueType(1) == MCT_UInt1);

	// The parameter is a parameter expression that keeps the pins of the collection.
	UMaterialExpressionTextureCollectionParameter* Parameter = AddExpression<UMaterialExpressionTextureCollectionParameter>(*Material);
	CHECK(B3CCaption(Parameter) == TEXT("Texture Collection Parameter"));
	CHECK(Parameter->bIsParameterExpression);
	CHECK(Parameter->Outputs.Num() == 2);
	CHECK(Parameter->SortPriority == 32);
	CHECK(Parameter->HasAParameterName());
	CHECK(Parameter->CanRenameNode());
	Parameter->SetParameterName(TEXT("Atlas"));
	CHECK(Parameter->GetParameterName() == FName(TEXT("Atlas")));
	CHECK(Parameter->GetEditableName() == TEXT("Atlas"));
	Parameter->SetEditableName(TEXT("Sheet"));
	CHECK(Parameter->ParameterName == FName(TEXT("Sheet")));
	CHECK(&Parameter->GetParameterExpressionId() == &Parameter->ExpressionGUID);

	FString Message;
	CHECK_FALSE(Parameter->TextureCollectionIsValid(nullptr, Message));
	CHECK(Message == TEXT("Requires valid texture collection"));

	// Setting the value by name stores the collection only for the name of the parameter.
	const TStrongObjectPtr<UTextureCollection> Textures(NewObject<UTextureCollection>(GetTransientPackage(), NAME_None, RF_Transient));
	FMaterialParameterMetadata NewValue;
	NewValue.Value = Textures.Get();
	CHECK_FALSE(Parameter->SetParameterValue(TEXT("Other"), NewValue, EMaterialExpressionSetParameterValueFlags::None));
	CHECK(Parameter->TextureCollection == nullptr);
	CHECK(Parameter->SetParameterValue(TEXT("Sheet"), NewValue, EMaterialExpressionSetParameterValueFlags::None));
	CHECK(Parameter->TextureCollection == Textures.Get());
	CHECK(Parameter->TextureCollectionIsValid(Parameter->TextureCollection, Message));
	FMaterialParameterMetadata Metadata;
	CHECK(Parameter->GetParameterValue(Metadata));
	CHECK(Metadata.Value.Type == EMaterialParameterType::TextureCollection);

	// The object from the collection types its pins from the texture type.
	UMaterialExpressionTextureObjectFromCollection* FromCollection = AddExpression<UMaterialExpressionTextureObjectFromCollection>(*Material);
	CHECK(B3CCaption(FromCollection) == TEXT("Texture Object From Collection"));
	CHECK(FromCollection->GetInputValueType(0) == MCT_TextureCollection);
	CHECK(FromCollection->GetInputValueType(1) == MCT_UInt1);
	CHECK(FromCollection->GetOutputValueType(0) == MCT_Texture2D);
	FromCollection->TextureType = ETextureCollectionMemberType::TextureCube;
	CHECK(FromCollection->GetOutputValueType(0) == MCT_TextureCube);
	FromCollection->TextureType = ETextureCollectionMemberType::Texture2DArray;
	CHECK(FromCollection->GetOutputValueType(0) == MCT_Texture2DArray);
	FromCollection->TextureType = ETextureCollectionMemberType::TextureCubeArray;
	CHECK(FromCollection->GetOutputValueType(0) == MCT_TextureCubeArray);
	FromCollection->TextureType = ETextureCollectionMemberType::TextureVolume;
	CHECK(FromCollection->GetOutputValueType(0) == MCT_VolumeTexture);
	CHECK(MaterialValueTypeFromTextureCollectionMemberType(ETextureCollectionMemberType::Texture2D) == MCT_Texture2D);
}

TEST_CASE("MaterialBuild::Batch3CollectionExpressions::A collection parameter translates", "[MaterialBuild][Batch3CollectionExpressions]")
{
	// A scalar and a vector of the collection are read as members of its uniform.
	const TStrongObjectPtr<UMaterialParameterCollection> Collection = B3CNewCollection(5);
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionCollectionParameter* Parameter = AddExpression<UMaterialExpressionCollectionParameter>(*Material);
	Parameter->Collection = Collection.Get();
	Parameter->ParameterName = Collection->ScalarParameters[0].ParameterName;
	Parameter->ParameterId = Collection->ScalarParameters[0].Id;
	Material->GetEditorOnlyData()->Roughness.Connect(0, Parameter);

	const FTranslation Translation = Translate(*Material);
	INFO(Translation.AllErrors());
	REQUIRE(Translation.bSucceeded);
	CHECK(Translation.UniformTable.ParameterCollections.Num() == 1);
	CHECK(B3CRoughness(Translation.MaterialSource) == TEXT("PixelMaterialInputs.Roughness = MaterialCollection0.Vectors[0].x;"));
}

TEST_CASE("MaterialBuild::Batch3CollectionExpressions::A collection parameter without a collection reports it", "[MaterialBuild][Batch3CollectionExpressions]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionCollectionParameter* Parameter = AddExpression<UMaterialExpressionCollectionParameter>(*Material);
	Material->GetEditorOnlyData()->Roughness.Connect(0, Parameter);
	const FTranslation Translation = Translate(*Material);
	CHECK_FALSE(Translation.bSucceeded);
	CHECK(Translation.HasError(TEXT("CollectionParameter has invalid Collection!")));

	// A collection that has no parameter under the id reports the name.
	const TStrongObjectPtr<UMaterialParameterCollection> Collection = B3CNewCollection(0);
	Parameter->Collection = Collection.Get();
	Parameter->ParameterName = TEXT("Missing");
	const FTranslation Missing = Translate(*Material);
	CHECK_FALSE(Missing.bSucceeded);
	CHECK(Missing.HasError(TEXT("CollectionParameter has invalid parameter Missing")));
}

TEST_CASE("MaterialBuild::Batch3CollectionExpressions::A collection transform translates", "[MaterialBuild][Batch3CollectionExpressions]")
{
	const TStrongObjectPtr<UMaterialParameterCollection> Collection = B3CNewCollection(5);
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();

	UMaterialExpressionConstant3Vector* Position = AddExpression<UMaterialExpressionConstant3Vector>(*Material);
	Position->Constant = FLinearColor(1.f, 2.f, 3.f);
	UMaterialExpressionCollectionTransform* Transform = AddExpression<UMaterialExpressionCollectionTransform>(*Material);
	Transform->Collection = Collection.Get();
	Transform->ParameterName = Collection->VectorParameters[0].ParameterName;
	Transform->ParameterId = Collection->VectorParameters[0].Id;
	Transform->Input.Connect(0, Position);
	Material->GetEditorOnlyData()->BaseColor.Connect(0, Transform);

	for (const EParameterCollectionTransformType Type : { EParameterCollectionTransformType::Position, EParameterCollectionTransformType::Vector, EParameterCollectionTransformType::Projection })
	{
		Transform->TransformType = Type;
		const FTranslation Translation = Translate(*Material);
		INFO(Translation.AllErrors());
		CHECK(Translation.bSucceeded);
		CHECK(Translation.UniformTable.ParameterCollections.Num() == 1);
	}

	// A matrix needs its vectors after the parameter.
	const TStrongObjectPtr<UMaterialParameterCollection> Short = B3CNewCollection(3);
	Transform->Collection = Short.Get();
	Transform->ParameterName = Short->VectorParameters[0].ParameterName;
	Transform->ParameterId = Short->VectorParameters[0].Id;
	Transform->TransformType = EParameterCollectionTransformType::Position;
	const FTranslation TooShort = Translate(*Material);
	CHECK_FALSE(TooShort.bSucceeded);
	CHECK(TooShort.HasError(TEXT("CollectionTransform parameter Row0 requires 4 vectors for Position or Projection matrix")));

	// A scalar is not a matrix.
	Transform->ParameterName = Short->ScalarParameters[0].ParameterName;
	Transform->ParameterId = Short->ScalarParameters[0].Id;
	const FTranslation Scalar = Translate(*Material);
	CHECK_FALSE(Scalar.bSucceeded);
	CHECK(Scalar.HasError(TEXT("CollectionTransform parameter Wetness is scalar, vectors are required")));
}

TEST_CASE("MaterialBuild::Batch3CollectionExpressions::A texture collection translates", "[MaterialBuild][Batch3CollectionExpressions]")
{
	const TStrongObjectPtr<UTextureCollection> Textures(NewObject<UTextureCollection>(GetTransientPackage(), NAME_None, RF_Transient));
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionTextureCollection* Collection = AddExpression<UMaterialExpressionTextureCollection>(*Material);
	Collection->TextureCollection = Textures.Get();
	Material->GetEditorOnlyData()->Roughness.Connect(1, Collection);

	const FTranslation Translation = Translate(*Material);
	INFO(Translation.AllErrors());
	REQUIRE(Translation.bSucceeded);
	CHECK(B3CRoughness(Translation.MaterialSource) == TEXT("PixelMaterialInputs.Roughness = MaterialFloat(_3);"));
}

}

#endif // WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR
