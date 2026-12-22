// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The material parameter collection and texture collection expression classes the cooker of a game without Engine loads.
// Their legacy translation is in Engine, in overrides of FMaterialExpressionTranslation.

#include "Materials/MaterialExpressionCollectionParameter.h"
#include "Materials/MaterialExpressionCollectionTransform.h"
#include "Materials/MaterialExpressionTextureCollection.h"
#include "Materials/MaterialExpressionTextureCollectionParameter.h"
#include "Materials/MaterialExpressionTextureObjectFromCollection.h"

#if WITH_EDITOR
#include "MaterialCachedData.h"
#include "Materials/IMaterialCachedExpressionAnalysis.h"
#include "Materials/MaterialExpressionParameter.h"
#include "Materials/MaterialParameterCollection.h"
#include "Materials/MaterialParameters.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialExpressionHelpers.h"

using MIR::FValueRef;

//
//	UMaterialExpressionCollectionParameter
//
UMaterialExpressionCollectionParameter::UMaterialExpressionCollectionParameter(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bCollapsed = false;
}


void UMaterialExpressionCollectionParameter::PostLoad()
{
	if (Collection)
	{
		Collection->ConditionalPostLoad();
		ParameterName = Collection->GetParameterName(ParameterId);
	}

	Super::PostLoad();
}

void UMaterialExpressionCollectionParameter::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	if (Collection)
	{
		// A scalar and a vector can share a name, so keep the current Id while it still points at a parameter with this name
		if (Collection->GetParameterName(ParameterId) != ParameterName)
		{
			ParameterId = Collection->GetParameterId(ParameterName);
		}
	}
	else
	{
		ParameterId = FGuid();
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

void UMaterialExpressionCollectionParameter::GetCaption(TArray<FString>& OutCaptions) const
{
	FString TypePrefix;

	if (Collection)
	{
		int32 ParameterIndex = -1;
		int32 ComponentIndex = -1;
		Collection->GetParameterIndex(ParameterId, ParameterIndex, ComponentIndex);

		if (ComponentIndex == -1)
		{
			TypePrefix = TEXT("(float4) ");
		}
		else
		{
			TypePrefix = TEXT("(float1) ");
		}
	}

	OutCaptions.Add(TypePrefix + TEXT("Collection Param"));

	if (Collection)
	{
		OutCaptions.Add(Collection->GetName());
		OutCaptions.Add(FString("'") + ParameterName.ToString() + TEXT("'"));
	}
	else
	{
		OutCaptions.Add(TEXT("Unspecified"));
	}
}

void UMaterialExpressionCollectionParameter::AnalyzeCachedData(IMaterialCachedExpressionAnalysis& Analysis)
{
	if (Collection)
	{
		FMaterialParameterCollectionInfo NewInfo;
		NewInfo.ParameterCollection = Collection;
		NewInfo.StateId = Collection->StateId;
		Analysis.GetData().ParameterCollectionInfos.AddUnique(NewInfo);
	}
}

bool UMaterialExpressionCollectionParameter::GetParameterValue(FMaterialParameterMetadata& OutMeta) const
{
	OutMeta.Value = FMaterialParameterValue(Collection.Get());
	OutMeta.Description = Desc;
	OutMeta.ExpressionGuid = ExpressionGUID;
	OutMeta.Group = Group;
	OutMeta.SortPriority = SortPriority;
	return true;
}

bool UMaterialExpressionCollectionParameter::SetParameterValue(const FName& Name, const FMaterialParameterMetadata& Meta, EMaterialExpressionSetParameterValueFlags Flags)
{
	if (Name == ParameterName && Meta.Value.Type == EMaterialParameterType::ParameterCollection)
	{
		if (UMaterialParameterCollection* ParameterCollection = Cast<UMaterialParameterCollection>(Meta.Value.ParameterCollection))
		{
			if (Collection != ParameterCollection)
			{
				Collection = ParameterCollection;
				if (EnumHasAnyFlags(Flags, EMaterialExpressionSetParameterValueFlags::SendPostEditChangeProperty))
				{
					UE::Materials::SendPostEditChangeProperty(this, GET_MEMBER_NAME_STRING_CHECKED(ThisClass, Collection));
				}
			}
			return true;
		}
	}
	return false;
}

bool UMaterialExpressionCollectionParameter::MatchesSearchQuery(const TCHAR* SearchQuery)
{
	if (ParameterName.ToString().Contains(SearchQuery))
	{
		return true;
	}

	if (Collection && Collection->GetName().Contains(SearchQuery))
	{
		return true;
	}

	return Super::MatchesSearchQuery(SearchQuery);
}

// Returns null on success, otherwise the error value for the caller to flow.
static FValueRef GetExpressionCollectionParameter(FMaterialEmitter& Em, UMaterialParameterCollection* Collection, FName ParameterName, const FGuid& ParameterId, int32& OutParamIndex, int32& OutComponentIndex)
{
	if (!Collection)
	{
		return Em.Errorf(TEXT("CollectionParameter has invalid Collection!"));
	}

	Collection->GetParameterIndex(ParameterId, OutParamIndex, OutComponentIndex);
	if (OutParamIndex == INDEX_NONE)
	{
		return Em.Errorf(TEXT("CollectionParameter has invalid parameter %s"), *ParameterName.ToString());
	}

	return {};
}

void UMaterialExpressionCollectionParameter::Build(FMaterialEmitter& Em)
{
	int32 ParameterIndex = INDEX_NONE;
	int32 ComponentIndex = INDEX_NONE;
	UE_MIR_CHECK(Em, GetExpressionCollectionParameter(Em, Collection, ParameterName, ParameterId, ParameterIndex, ComponentIndex));

	Em.Output(0, Em.ParameterCollectionMember(Collection, ParameterId));
}

//
//	UMaterialExpressionCollectionTransform
//
UMaterialExpressionCollectionTransform::UMaterialExpressionCollectionTransform(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bCollapsed = false;
	bHidePreviewWindow = true;
}


void UMaterialExpressionCollectionTransform::PostLoad()
{
	if (Collection)
	{
		Collection->ConditionalPostLoad();
		ParameterName = Collection->GetParameterName(ParameterId);
	}

	Super::PostLoad();
}

void UMaterialExpressionCollectionTransform::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	if (Collection)
	{
		// A scalar and a vector can share a name, so keep the current Id while it still points at a parameter with this name
		if (Collection->GetParameterName(ParameterId) != ParameterName)
		{
			ParameterId = Collection->GetParameterId(ParameterName);
		}
	}
	else
	{
		ParameterId = FGuid();
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

void UMaterialExpressionCollectionTransform::GetCaption(TArray<FString>& OutCaptions) const
{
	FString TypePrefix;

	if (Collection)
	{
		int32 ParameterIndex = -1;
		int32 ComponentIndex = -1;
		Collection->GetParameterIndex(ParameterId, ParameterIndex, ComponentIndex);

		if (ParameterIndex == -1)
		{
			TypePrefix = TEXT("(Needs name)");
		}
		else if (ComponentIndex != -1)
		{
			TypePrefix = TEXT("(Needs vector type)");
		}
		else if (TransformType == EParameterCollectionTransformType::Position || TransformType == EParameterCollectionTransformType::Projection)
		{
			if (ParameterIndex + 4 > Collection->GetTotalVectorStorage())
			{
				TypePrefix = TEXT("(Needs 4 vectors)");
			}
			else if (TransformType == EParameterCollectionTransformType::Position)
			{
				TypePrefix = TEXT("(Position)");
			}
			else
			{
				TypePrefix = TEXT("(Projection)");
			}
		}
		else if (TransformType == EParameterCollectionTransformType::Vector)
		{
			if (ParameterIndex + 3 > Collection->GetTotalVectorStorage())
			{
				TypePrefix = TEXT("(Needs 3 vectors)");
			}
			else
			{
				TypePrefix = TEXT("(Vector)");
			}
		}
		else
		{
			if (ParameterIndex + 5 > Collection->GetTotalVectorStorage())
			{
				TypePrefix = TEXT("(Needs 5 vectors)");
			}
			else if (TransformType == EParameterCollectionTransformType::LocalToWorld)
			{
				TypePrefix = TEXT("(Local to World)");
			}
			else
			{
				check(TransformType == EParameterCollectionTransformType::WorldToLocal);
				TypePrefix = TEXT("(World to Local)");
			}
		}
	}
	else
	{
		TypePrefix = TEXT("(Needs collection)");
	}

	OutCaptions.Add(TypePrefix + TEXT(" Collection Transform"));

	if (Collection)
	{
		OutCaptions.Add(Collection->GetName());
		OutCaptions.Add(FString("'") + ParameterName.ToString() + TEXT("'"));
	}
	else
	{
		OutCaptions.Add(TEXT("Unspecified"));
	}
}

void UMaterialExpressionCollectionTransform::AnalyzeCachedData(IMaterialCachedExpressionAnalysis& Analysis)
{
	if (Collection)
	{
		FMaterialParameterCollectionInfo NewInfo;
		NewInfo.ParameterCollection = Collection;
		NewInfo.StateId = Collection->StateId;
		Analysis.GetData().ParameterCollectionInfos.AddUnique(NewInfo);
	}
}


bool UMaterialExpressionCollectionTransform::MatchesSearchQuery(const TCHAR* SearchQuery)
{
	if (ParameterName.ToString().Contains(SearchQuery))
	{
		return true;
	}

	if (Collection && Collection->GetName().Contains(SearchQuery))
	{
		return true;
	}

	return Super::MatchesSearchQuery(SearchQuery);
}

void UMaterialExpressionCollectionTransform::Build(FMaterialEmitter& Em)
{
	int32 ParameterIndex = INDEX_NONE;
	int32 ComponentIndex = INDEX_NONE;
	UE_MIR_CHECK(Em, GetExpressionCollectionParameter(Em, Collection, ParameterName, ParameterId, ParameterIndex, ComponentIndex));

	if (ComponentIndex != INDEX_NONE)
	{
		UE_MIR_ERROR(Em, TEXT("CollectionTransform parameter %s is scalar, vectors are required"), *ParameterName.ToString());
	}

	FValueRef Value = Em.CheckIsPrimitive(Em.Input(&Input));

	UE_MIR_CHECK(Em, Value);

	// Compatibility mode: a connected input with no value gives no value.
	if (!Value)
	{
		return;
	}

	if (!Value->Type.IsAnyFloat() || Value->Type.GetPrimitive().NumRows != 1 || Value->Type.GetPrimitive().NumColumns < 3)
	{
		UE_MIR_ERROR(Em, TEXT("CollectionTransform requires float3 vector input"));
	}

	int32 NumVectors = 0;
	if (TransformType == EParameterCollectionTransformType::Position || TransformType == EParameterCollectionTransformType::Projection)
	{
		if (ParameterIndex + 4 > Collection->GetTotalVectorStorage())
		{
			UE_MIR_ERROR(Em, TEXT("CollectionTransform parameter %s requires 4 vectors for Position or Projection matrix"), *ParameterName.ToString());
		}
		NumVectors = 4;
	}
	else if (TransformType == EParameterCollectionTransformType::Vector)
	{
		if (ParameterIndex + 3 > Collection->GetTotalVectorStorage())
		{
			UE_MIR_ERROR(Em, TEXT("CollectionTransform parameter %s requires 3 vectors for Vector matrix"), *ParameterName.ToString());
		}
		NumVectors = 3;
	}
	else
	{
		check(TransformType == EParameterCollectionTransformType::LocalToWorld || TransformType == EParameterCollectionTransformType::WorldToLocal);
		if (ParameterIndex + 5 > Collection->GetTotalVectorStorage())
		{
			UE_MIR_ERROR(Em, TEXT("CollectionTransform parameter %s requires 5 vectors for LWC Matrix"), *ParameterName.ToString());
		}
		NumVectors = 5;
	}

	TArray<FValueRef, TFixedAllocator<5>> CollectionParameters;

	for (int32 i = 0; i < NumVectors; i++)
	{
		CollectionParameters.Add(Em.ParameterCollectionVector(Collection, ParameterIndex + i));
	}

	MIR::FValueRef Result;

	// Matrix transforms cobbled together from primitive ops (rather than using mul or LWCMultiply), so analytic derivatives are supported for free
	if (TransformType == EParameterCollectionTransformType::Vector)
	{
		// Treat input as a direction vector (w = 0)
		Value = Em.Cast(Value, MIR::FType::MakeFloatVector(3));

		Result =        Em.Multiply(Em.Subscript(Value, 0), Em.Swizzle(CollectionParameters[0], MIR::FSwizzleMask::XYZ()));
		Result = Em.Add(Em.Multiply(Em.Subscript(Value, 1), Em.Swizzle(CollectionParameters[1], MIR::FSwizzleMask::XYZ())), Result);
		Result = Em.Add(Em.Multiply(Em.Subscript(Value, 2), Em.Swizzle(CollectionParameters[2], MIR::FSwizzleMask::XYZ())), Result);
	}
	else if (TransformType == EParameterCollectionTransformType::Projection)
	{
		// Optimized to save many ALU for a standard perspective or orthographic projection matrix, where most of the elements of the matrix are zero.
		Result = Em.Vector4(
			Em.Multiply(Em.Subscript(Value, 0), Em.Subscript(CollectionParameters[0], 0)),														// Value.x * Matrix._00
			Em.Multiply(Em.Subscript(Value, 1), Em.Subscript(CollectionParameters[1], 1)),														// Value.y * Matrix._11
			Em.Add(Em.Multiply(Em.Subscript(Value, 2), Em.Subscript(CollectionParameters[2], 2)), Em.Subscript(CollectionParameters[3], 2)),	// Value.z * Matrix._22 + Matrix._32
			Em.Add(Em.Multiply(Em.Subscript(Value, 2), Em.Subscript(CollectionParameters[2], 3)), Em.Subscript(CollectionParameters[3], 3)));	// Value.z * Matrix._23 + Matrix._33
	}
	else
	{
		// Position, LocalToWorld, WorldToLocal
		if (TransformType == EParameterCollectionTransformType::WorldToLocal)
		{
			// Pre subtract tile value, to convert this to float (LWC inverse matrices have their tile negated, so adding means we are subtracting the tile value).
			// The tile value only applies to XYZ -- if the input Value has a fourth component, the Add operation will pad the tile argument with zero if needed.
			Value = Em.Add(Em.CastToScalarKind(Value, MIR::EScalarKind::Double), Em.LWCTile(Em.Swizzle(CollectionParameters[4], MIR::FSwizzleMask::XYZ())));
		}

		Value = Em.CastToFloatKind(Value);

		// If a 3-element vector is provided as input, we want to generate a 3-element vector as output.  Swizzle the collection parameters to achieve this.
		if (Value->Type.GetPrimitive().NumColumns == 3)
		{
			for (int32 i = 0; i < 4; i++)
			{
				CollectionParameters[i] = Em.Swizzle(CollectionParameters[i], MIR::FSwizzleMask::XYZ());
			}
		}

		Result =        Em.Multiply(Em.Subscript(Value, 0), CollectionParameters[0]);
		Result = Em.Add(Em.Multiply(Em.Subscript(Value, 1), CollectionParameters[1]), Result);
		Result = Em.Add(Em.Multiply(Em.Subscript(Value, 2), CollectionParameters[2]), Result);

		if (Value->Type.GetPrimitive().NumColumns == 3)
		{
			// Treat input as a translation vector (w = 1)
			Result = Em.Add(CollectionParameters[3], Result);
		}
		else
		{
			// Treat input as a homogenous vector (w = user specified)
			Result = Em.Add(Em.Multiply(Em.Subscript(Value, 3), CollectionParameters[3]), Result);
		}

		if (TransformType == EParameterCollectionTransformType::LocalToWorld)
		{
			// Post add tile value, to convert this to LWC
			Result = Em.Add(Em.CastToScalarKind(Result, MIR::EScalarKind::Double), Em.LWCTile(Em.Swizzle(CollectionParameters[4], MIR::FSwizzleMask::XYZ())));
		}
	}

	Em.Output(0, Result);
}

//
// UMaterialExpressionTextureCollection
//

UMaterialExpressionTextureCollection::UMaterialExpressionTextureCollection(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Outputs.Reset();
	Outputs.Emplace(TEXT("TextureCollection"));
	Outputs.Emplace(TEXT("TextureCount"));

	bShowOutputNameOnPin = true;
}

void UMaterialExpressionTextureCollection::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Emplace(TEXT("Texture Collection"));
}

EMaterialValueType UMaterialExpressionTextureCollection::GetOutputValueType(int32 OutputIndex)
{
	if (OutputIndex == 1)
	{
		return MCT_UInt1;
	}

	return MCT_TextureCollection;
}

// Shared output emission for UMaterialExpressionTextureCollection and UMaterialExpressionTextureCollectionParameter.
// Output 0 is the collection value, output 1 is its runtime element count.
static void EmitTextureCollectionOutputs(FMaterialEmitter& Em, FValueRef CollectionValue)
{
	Em.Output(0, CollectionValue);
	Em.Output(1, Em.TextureCollectionCount(CollectionValue));
}

void UMaterialExpressionTextureCollection::Build(FMaterialEmitter& Em)
{
	EmitTextureCollectionOutputs(Em, Em.TextureCollectionUniform(NAME_None, TextureCollection));
}

//
// UMaterialExpressionTextureCollectionParameter
//

UMaterialExpressionTextureCollectionParameter::UMaterialExpressionTextureCollectionParameter(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bIsParameterExpression = true;
}

void UMaterialExpressionTextureCollectionParameter::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Emplace(TEXT("Texture Collection Parameter"));
}

bool UMaterialExpressionTextureCollectionParameter::CanRenameNode() const
{
	return true;
}

FString UMaterialExpressionTextureCollectionParameter::GetEditableName() const
{
	return ParameterName.ToString();
}

void UMaterialExpressionTextureCollectionParameter::SetEditableName(const FString& NewName)
{
	ParameterName = *NewName;
}

bool UMaterialExpressionTextureCollectionParameter::HasAParameterName() const
{
	return true;
}

FName UMaterialExpressionTextureCollectionParameter::GetParameterName() const
{
	return ParameterName;
}

void UMaterialExpressionTextureCollectionParameter::SetParameterName(const FName& Name)
{
	ParameterName = Name;
}

void UMaterialExpressionTextureCollectionParameter::ValidateParameterName(const bool bAllowDuplicateName)
{
	ValidateParameterNameInternal(this, Material, bAllowDuplicateName);
}

bool UMaterialExpressionTextureCollectionParameter::GetParameterValue(FMaterialParameterMetadata& OutMeta) const
{
	OutMeta.Value = TextureCollection;
	OutMeta.Description = Desc;
	OutMeta.ExpressionGuid = ExpressionGUID;
	OutMeta.Group = Group;
	OutMeta.SortPriority = SortPriority;
	return true;
}

bool UMaterialExpressionTextureCollectionParameter::SetParameterValue(const FName& Name, const FMaterialParameterMetadata& Meta, EMaterialExpressionSetParameterValueFlags Flags)
{
	if (Meta.Value.Type == EMaterialParameterType::TextureCollection)
	{
		if (SetParameterValue(Name, Meta.Value.TextureCollection, Flags))
		{
			if (EnumHasAnyFlags(Flags, EMaterialExpressionSetParameterValueFlags::AssignGroupAndSortPriority))
			{
				Group = Meta.Group;
				SortPriority = Meta.SortPriority;
			}
			return true;
		}
	}
	return false;
}

bool UMaterialExpressionTextureCollectionParameter::TextureCollectionIsValid(UTextureCollection* InTextureCollection, FString& OutMessage)
{
	if (!InTextureCollection)
	{
		OutMessage = TEXT("Requires valid texture collection");
		return false;
	}

	return true;
}

bool UMaterialExpressionTextureCollectionParameter::SetParameterValue(const FName& InParameterName, UTextureCollection* InValue, EMaterialExpressionSetParameterValueFlags Flags)
{
	if (InParameterName == ParameterName)
	{
		if (TextureCollection != InValue)
		{
			TextureCollection = InValue;
			if (EnumHasAnyFlags(Flags, EMaterialExpressionSetParameterValueFlags::SendPostEditChangeProperty))
			{
				UE::Materials::SendPostEditChangeProperty(this, GET_MEMBER_NAME_STRING_CHECKED(ThisClass, TextureCollection));
			}
		}
		return true;
	}
	return false;
}

FGuid& UMaterialExpressionTextureCollectionParameter::GetParameterExpressionId()
{
	return ExpressionGUID;
}

void UMaterialExpressionTextureCollectionParameter::Build(FMaterialEmitter& Em)
{
	EmitTextureCollectionOutputs(Em, MaterialTranslation::BuildParameterValue(Em, this));
}

//
// UMaterialExpressionTextureObjectFromCollection
//
EMaterialValueType UMaterialExpressionTextureObjectFromCollection::GetInputValueType(int32 InputIndex)
{
	if (InputIndex == 0)
	{
		return MCT_TextureCollection;
	}

	return MCT_UInt1;
}

EMaterialValueType UMaterialExpressionTextureObjectFromCollection::GetOutputValueType(int32 OutputIndex)
{
	return MaterialValueTypeFromTextureCollectionMemberType(TextureType);
}

void UMaterialExpressionTextureObjectFromCollection::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Emplace(TEXT("Texture Object From Collection"));
}

// Maps the front-end ETextureCollectionMemberType to the MIR FType expected by Em.TextureFromCollection.
// Keeps the enum confined to the material-graph adapter layer; MIR speaks only in FType.
static MIR::FType MIRTypeForCollectionMember(ETextureCollectionMemberType MemberType)
{
	switch (MemberType)
	{
		case ETextureCollectionMemberType::Texture2D:        return MIR::FType::MakeTexture2D();
		case ETextureCollectionMemberType::TextureCube:      return MIR::FType::MakeTextureCube();
		case ETextureCollectionMemberType::Texture2DArray:   return MIR::FType::MakeTexture2DArray();
		case ETextureCollectionMemberType::TextureCubeArray: return MIR::FType::MakeTextureCubeArray();
		case ETextureCollectionMemberType::TextureVolume:    return MIR::FType::MakeTexture3D();
	}
	checkNoEntry();
	return MIR::FType::MakeTexture2D();
}

void UMaterialExpressionTextureObjectFromCollection::Build(FMaterialEmitter& Em)
{
	FValueRef CollectionValue = Em.InputDefault(&TextureCollection, [&Em, this] { return Em.TextureCollectionUniform(NAME_None, TextureCollectionObject); });
	FValueRef IndexValue = Em.InputDefaultInt(&CollectionIndex, ConstCollectionIndex);

	Em.Output(0, Em.TextureFromCollection(CollectionValue, IndexValue, MIRTypeForCollectionMember(TextureType)));
}

#endif // WITH_EDITOR
