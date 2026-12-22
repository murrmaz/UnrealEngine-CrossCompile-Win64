// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The legacy translation of the external code expressions is in Engine, in an override of FMaterialExpressionTranslation.

#include "Materials/MaterialExpressionExternalCodeBase.h"

#if WITH_EDITOR

#include "MaterialCachedData.h"
#include "Materials/IMaterialCachedExpressionAnalysis.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialTranslationQueries.h"

void UMaterialExpressionExternalCodeBase::Build(FMaterialEmitter& Em)
{
	BuildExternalCode(Em);
}

void UMaterialExpressionExternalCodeBase::AnalyzeCachedData(IMaterialCachedExpressionAnalysis& Analysis)
{
	Analysis.GetData().EditorOnlyData->ReferencedExternalCodeExpressionClasses.AddUnique(GetClass());
}

MIR::FValueRef UMaterialExpressionExternalCodeBase::EmitExternalCode(FMaterialEmitter& Em, int32 Index, TConstArrayView<MIR::FValueRef> Arguments) const
{
	checkf(Index >= 0 && Index < ExternalCodeIdentifiers.Num(),
		TEXT("External code identifier index (%d) out of bounds; Upper bound is %d"), Index, ExternalCodeIdentifiers.Num());

	// Read of leaf extern value -- mark as passthrough to allow scoping of precision markup via FPrecisionCast, to avoid affecting all instances of the value.
	return Em.Builtin(ExternalCodeIdentifiers[Index], Arguments).AsPassthrough();
}

void UMaterialExpressionExternalCodeBase::BuildExternalCode(FMaterialEmitter& Em, TConstArrayView<MIR::FValueRef> Arguments)
{
	// If the external code expression has only one identifier, evaluate it and flow its result to all expression outputs.
	if (ExternalCodeIdentifiers.Num() == 1)
	{
		MIR::FValueRef ExternValue = EmitExternalCode(Em, 0, Arguments);

		// The "else" case below calls Em.Output, which handles precision markup, but OutputsWithComponentMask does not.  It never calls
		// Em.Output(int32,FValueRef), and instead directly calls the lower level Em.Output(const FExpressionOutput*, FValueRef).
		// Handle precision here.
		const MIR::EPrecisionFlags PrecisionMarkup = MaterialTranslation::GetPrecisionFlags(Precision);

		if (PrecisionMarkup != MIR::EPrecisionFlags::None)
		{
			// We don't want to add precision markup to the canonical version of the external code value, otherwise a single reference
			// with precision markup affects all instances.  Use a precision cast to avoid this.
			ExternValue = Em.PrecisionCast(ExternValue, PrecisionMarkup);
		}

		Em.OutputsWithComponentMask(ExternValue);
	}
	else
	{
		// Make sure the number of identifiers perfectly matches the number of expression outputs.
		if (ExternalCodeIdentifiers.Num() != GetOutputs().Num())
		{
			UE_MIR_ERROR(Em, TEXT("Internal Error: The number of external code identifiers (%d) does not match the number of expression outputs (%d) in expression '%s'."),
				ExternalCodeIdentifiers.Num(), GetOutputs().Num(), *GetName());
		}

		// Evaluate each external code identifier separately and flow it to its own matching expression output only.
		for (int32 OutputIndex = 0; OutputIndex < ExternalCodeIdentifiers.Num(); ++OutputIndex)
		{
			Em.Output(OutputIndex, EmitExternalCode(Em, OutputIndex, Arguments));
		}
	}
}

#endif // WITH_EDITOR
