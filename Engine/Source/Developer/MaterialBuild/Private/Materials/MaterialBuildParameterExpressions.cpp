// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The parameter expression classes the cooker of a game without Engine loads. Their legacy translation is in Engine, in overrides of
// FMaterialExpressionTranslation.

#include "Materials/MaterialExpressionParameter.h"
#include "Materials/MaterialExpressionScalarParameter.h"
#include "Materials/MaterialExpressionVectorParameter.h"

#if WITH_EDITOR
#include "Materials/IMaterialBuildEngineHost.h"
#include "Materials/Material.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialFunction.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialExpressionHelpers.h"
#include "PrimitiveUniformShaderConstants.h"
#include "Shader/ShaderTypes.h"
#endif // WITH_EDITOR

FName UMaterialExpressionParameter::ParameterDefaultName = TEXT("Param");

UMaterialExpressionParameter::UMaterialExpressionParameter(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	// Structure to hold one-time initialization
	struct FConstructorStatics
	{
		FName ParameterName;
		FConstructorStatics()
			: ParameterName(UMaterialExpressionParameter::ParameterDefaultName)
		{
		}
	};
	static FConstructorStatics ConstructorStatics;

	bIsParameterExpression = true;
	ParameterName = ConstructorStatics.ParameterName;

#if WITH_EDITORONLY_DATA
	bCollapsed = false;
#endif
}

UMaterialExpressionVectorParameter::UMaterialExpressionVectorParameter(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
#if WITH_EDITORONLY_DATA
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("RGB"), 1, 1, 1, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT("R"), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("G"), 1, 0, 1, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("B"), 1, 0, 0, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT("A"), 1, 0, 0, 0, 1));
	Outputs.Add(FExpressionOutput(TEXT("RGBA"), 1, 1, 1, 1, 1));
	ApplyChannelNames();

	bShowOutputNameOnPin = true;
#endif // WITH_EDITORONLY_DATA
}

UMaterialExpressionScalarParameter::UMaterialExpressionScalarParameter(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
#if WITH_EDITORONLY_DATA
	bCollapsed = true;
#endif // WITH_EDITORONLY_DATA
}

#if WITH_EDITORONLY_DATA
void UMaterialExpressionVectorParameter::ApplyChannelNames()
{
	Outputs[1].OutputName = !ChannelNames.R.IsEmpty() ? FName(*ChannelNames.R.ToString()) : TEXT("R");
	Outputs[2].OutputName = !ChannelNames.G.IsEmpty() ? FName(*ChannelNames.G.ToString()) : TEXT("G");
	Outputs[3].OutputName = !ChannelNames.B.IsEmpty() ? FName(*ChannelNames.B.ToString()) : TEXT("B");
	Outputs[4].OutputName = !ChannelNames.A.IsEmpty() ? FName(*ChannelNames.A.ToString()) : TEXT("A");
}
#endif // WITH_EDITORONLY_DATA

#if WITH_EDITOR
void ValidateParameterNameInternal(class UMaterialExpression* ExpressionToValidate, class UMaterial* OwningMaterial, const bool bAllowDuplicateName)
{
	if (OwningMaterial != nullptr)
	{
		int32 NameIndex = 1;
		bool bFoundValidName = false;
		FName PotentialName;

		// Find an available unique name
		while (!bFoundValidName)
		{
			PotentialName = ExpressionToValidate->GetParameterName();

			// Parameters cannot be named Name_None, use the default name instead
			if (PotentialName == NAME_None)
			{
				PotentialName = UMaterialExpressionParameter::ParameterDefaultName;
			}

			if (!bAllowDuplicateName)
			{
				if (NameIndex != 1)
				{
					PotentialName.SetNumber(NameIndex);
				}

				bFoundValidName = true;

				for (const UMaterialExpression* Expression : OwningMaterial->GetEditorOnlyData()->ExpressionCollection.Expressions)
				{
					if (Expression != nullptr && Expression->HasAParameterName())
					{
						// Validate that the new name doesn't violate the expression's rules (by default, same name as another of the same class)
						if (Expression != ExpressionToValidate && Expression->GetParameterName() == PotentialName && Expression->HasClassAndNameCollision(ExpressionToValidate))
						{
							bFoundValidName = false;
							break;
						}
					}
				}

				++NameIndex;
			}
			else
			{
				bFoundValidName = true;
			}
		}

		if (bAllowDuplicateName)
		{
			// Check for any matching values
			for (UMaterialExpression* Expression : OwningMaterial->GetEditorOnlyData()->ExpressionCollection.Expressions)
			{
				if (Expression != nullptr && Expression->HasAParameterName())
				{
					// Name are unique per class type
					if (Expression != ExpressionToValidate && Expression->GetParameterName() == PotentialName && Expression->GetClass() == ExpressionToValidate->GetClass())
					{
						FMaterialParameterMetadata Meta;
						if (OwningMaterial->GetParameterValue(Expression->GetParameterType(), PotentialName, Meta))
						{
							const EMaterialExpressionSetParameterValueFlags Flags =
								EMaterialExpressionSetParameterValueFlags::SendPostEditChangeProperty |
								EMaterialExpressionSetParameterValueFlags::NoUpdateExpressionGuid;
							verify(ExpressionToValidate->SetParameterValue(PotentialName, Meta, Flags));
						}
						break;
					}
				}
			}
		}

		ExpressionToValidate->SetParameterName(PotentialName);
	}
}

bool UMaterialExpressionParameter::MatchesSearchQuery( const TCHAR* SearchQuery )
{
	if( ParameterName.ToString().Contains(SearchQuery) )
	{
		return true;
	}

	return Super::MatchesSearchQuery(SearchQuery);
}

FString UMaterialExpressionParameter::GetEditableName() const
{
	return ParameterName.ToString();
}

void UMaterialExpressionParameter::SetEditableName(const FString& NewName)
{
	ParameterName = *NewName;
}

void UMaterialExpressionParameter::ValidateParameterName(const bool bAllowDuplicateName)
{
	ValidateParameterNameInternal(this, Material, bAllowDuplicateName);
}

void UMaterialExpressionVectorParameter::Build(FMaterialEmitter& Em)
{
	MIR::FValueRef Value = MaterialTranslation::BuildParameterValue(Em, this);
	Em.Output(0, Em.Swizzle(Value, MIR::FSwizzleMask::XYZ()));
	Em.Output(1, Em.Subscript(Value, 0));
	Em.Output(2, Em.Subscript(Value, 1));
	Em.Output(3, Em.Subscript(Value, 2));
	Em.Output(4, Em.Subscript(Value, 3));
	Em.Output(5, Value);
}

void UMaterialExpressionVectorParameter::GetCaption(TArray<FString>& OutCaptions) const
{
	if (bUseCustomPrimitiveData)
	{
		FString IndexString = FString::Printf(TEXT("Index %d"), PrimitiveDataIndex);

		// Add info about remaining 3 components
		for (int i = 1; i < 4; i++)
		{
			// Append index if it's valid, otherwise append N/A
			if(PrimitiveDataIndex+i < FCustomPrimitiveDataLimits::NumCustomPrimitiveDataFloats)
			{
				IndexString.Append(FString::Printf(TEXT(", %d"), PrimitiveDataIndex+i));
			}
			else
			{
				IndexString.Append(FString::Printf(TEXT(", N/A")));
			}
		}

		OutCaptions.Add(IndexString); 
		OutCaptions.Add(FString::Printf(TEXT("Custom Primitive Data"))); 
	}
	else
	{
		OutCaptions.Add(FString::Printf(
			 TEXT("Param (%.3g,%.3g,%.3g,%.3g)"),
			 DefaultValue.R,
			 DefaultValue.G,
			 DefaultValue.B,
			 DefaultValue.A ));
	}

	OutCaptions.Add(FString::Printf(TEXT("'%s'"), *ParameterName.ToString())); 
}

bool UMaterialExpressionVectorParameter::SetParameterValue(FName InParameterName, FLinearColor InValue, EMaterialExpressionSetParameterValueFlags Flags)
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

void UMaterialExpressionVectorParameter::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	const FName PropertyName = PropertyChangedEvent.GetMemberPropertyName();

	if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, DefaultValue))
	{
		// Callback into the editor
		UE::MaterialBuild::GetEngineHost().OnNumericParameterDefaultChanged(*this, EMaterialParameterType::Vector, ParameterName, DefaultValue);
	}
	else if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, PrimitiveDataIndex))
	{
		// Clamp value
		const int32 PrimDataIndex = PrimitiveDataIndex;
		PrimitiveDataIndex = (uint8)FMath::Clamp(PrimDataIndex, 0, FCustomPrimitiveDataLimits::NumCustomPrimitiveDataFloats-1);
	}
	else if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, ChannelNames)
		&& !IsUsedAsChannelMask())
	{
		ApplyChannelNames();

		UE::MaterialBuild::GetEngineHost().ReconstructExpressionGraphNode(*this);
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

void UMaterialExpressionVectorParameter::ValidateParameterName(const bool bAllowDuplicateName)
{
	bool bOverrideDuplicateBehavior = false;
	TConstArrayView<TObjectPtr<UMaterialExpression>> Expressions;
	if (Material)
	{
		Expressions = Material->GetEditorOnlyData()->ExpressionCollection.Expressions;
	}
	else if (Function)
	{
		Expressions = Function->GetExpressions();
	}

	for (UMaterialExpression* Expression : Expressions)
	{
		if (Expression != nullptr && Expression->HasAParameterName())
		{
			UMaterialExpressionVectorParameter* VectorExpression = Cast<UMaterialExpressionVectorParameter>(Expression);
			if (VectorExpression
				&& GetParameterName() == VectorExpression->GetParameterName()
				&& IsUsedAsChannelMask() != VectorExpression->IsUsedAsChannelMask())
			{
				bOverrideDuplicateBehavior = true;
				break;
			}
		}
	}
	Super::ValidateParameterName(bOverrideDuplicateBehavior ? false : bAllowDuplicateName);
}

bool UMaterialExpressionVectorParameter::HasClassAndNameCollision(UMaterialExpression* OtherExpression) const
{
	UMaterialExpressionVectorParameter* VectorExpression = Cast<UMaterialExpressionVectorParameter>(OtherExpression);
	if (VectorExpression
		&& GetParameterName() == VectorExpression->GetParameterName()
		&& IsUsedAsChannelMask() != VectorExpression->IsUsedAsChannelMask())
	{
		return true;
	}
	return Super::HasClassAndNameCollision(OtherExpression);
}

void UMaterialExpressionScalarParameter::Build(FMaterialEmitter& Em)
{
	Em.Output(0, MaterialTranslation::BuildParameterValue(Em, this));
}

void UMaterialExpressionScalarParameter::GetCaption(TArray<FString>& OutCaptions) const
{
	if (bUseCustomPrimitiveData)
	{
		OutCaptions.Add(FString::Printf(TEXT("Index %d"), PrimitiveDataIndex)); 
		OutCaptions.Add(FString::Printf(TEXT("Custom Primitive Data"))); 
	}
	else
	{
		OutCaptions.Add(FString::Printf(
			 TEXT("Param (%.4g)"),
			DefaultValue )); 
	}
	 OutCaptions.Add(FString::Printf(TEXT("'%s'"), *ParameterName.ToString())); 
}

bool UMaterialExpressionScalarParameter::GetParameterValue(FMaterialParameterMetadata& OutMeta) const
{
	OutMeta.Value = DefaultValue;
	OutMeta.PrimitiveDataIndex = INDEX_NONE;
	OutMeta.ScalarMin = 0.f;
	OutMeta.ScalarMin = 0.f;
	OutMeta.ScalarEnumeration = nullptr;
	OutMeta.ScalarEnumerationIndex = INDEX_NONE;

	if (bUseCustomPrimitiveData)
	{
		OutMeta.PrimitiveDataIndex = PrimitiveDataIndex;
	}
	else
	{
		if (ControlType == EMaterialScalarParameterControlType::Numeric && SliderMax > SliderMin)
		{
			OutMeta.ScalarMin = SliderMin;
			OutMeta.ScalarMax = SliderMax;
		}
		else if (ControlType == EMaterialScalarParameterControlType::Enumeration)
		{
			OutMeta.ScalarEnumeration = Enumeration;
		}
		else if (ControlType == EMaterialScalarParameterControlType::EnumerationIndex)
		{
			OutMeta.ScalarEnumerationIndex = EnumerationIndex;
		}
	}

	return Super::GetParameterValue(OutMeta);
}

bool UMaterialExpressionScalarParameter::SetParameterValue(const FName& Name, const FMaterialParameterMetadata& Meta, EMaterialExpressionSetParameterValueFlags Flags)
{
	if (Meta.Value.Type == EMaterialParameterType::Scalar)
	{
		if (SetParameterValue(Name, Meta.Value.AsScalar(), Flags))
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

bool UMaterialExpressionScalarParameter::SetParameterValue(FName InParameterName, float InValue, EMaterialExpressionSetParameterValueFlags Flags)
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

void UMaterialExpressionScalarParameter::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	const FName PropertyName = PropertyChangedEvent.GetMemberPropertyName();

	if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, DefaultValue))
	{
		// Callback into the editor
		UE::MaterialBuild::GetEngineHost().OnNumericParameterDefaultChanged(*this, EMaterialParameterType::Scalar, ParameterName, DefaultValue);
	}
	else if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, PrimitiveDataIndex))
	{
		// Clamp value
		const int32 PrimDataIndex = PrimitiveDataIndex;
		PrimitiveDataIndex = (uint8)FMath::Clamp(PrimDataIndex, 0, FCustomPrimitiveDataLimits::NumCustomPrimitiveDataFloats-1);
	}
	Super::PostEditChangeProperty(PropertyChangedEvent);
}

void UMaterialExpressionScalarParameter::ValidateParameterName(const bool bAllowDuplicateName)
{
	bool bOverrideDuplicateBehavior = false;
	TConstArrayView<TObjectPtr<UMaterialExpression>> Expressions;
	if (Material)
	{
		Expressions = Material->GetEditorOnlyData()->ExpressionCollection.Expressions;
	}
	else if (Function)
	{
		Expressions = Function->GetExpressions();
	}

	for (UMaterialExpression* Expression : Expressions)
	{
		if (Expression != nullptr && Expression->HasAParameterName())
		{
			UMaterialExpressionScalarParameter* ScalarExpression = Cast<UMaterialExpressionScalarParameter>(Expression);
			if (ScalarExpression 
				&& GetParameterName() == ScalarExpression->GetParameterName() 
				&& IsUsedAsAtlasPosition() != ScalarExpression->IsUsedAsAtlasPosition())
			{
				bOverrideDuplicateBehavior = true;
				break;
			}
		}
	}
	Super::ValidateParameterName(bOverrideDuplicateBehavior ? false : bAllowDuplicateName);
}

bool UMaterialExpressionScalarParameter::HasClassAndNameCollision(UMaterialExpression* OtherExpression) const
{
	UMaterialExpressionScalarParameter* ScalarExpression = Cast<UMaterialExpressionScalarParameter>(OtherExpression);
	if (ScalarExpression
		&& GetParameterName() == ScalarExpression->GetParameterName()
		&& IsUsedAsAtlasPosition() != ScalarExpression->IsUsedAsAtlasPosition())
	{
		return true;
	}
	return Super::HasClassAndNameCollision(OtherExpression);
}
#endif // WITH_EDITOR
