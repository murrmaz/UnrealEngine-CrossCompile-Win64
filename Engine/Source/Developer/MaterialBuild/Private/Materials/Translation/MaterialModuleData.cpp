// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/Translation/MaterialModuleData.h"

#if WITH_EDITOR

#include "Materials/MaterialAggregate.h"
#include "Materials/MaterialAttributeDefinitions.h"
#include "Materials/MaterialAttributesAggregate.h"
#include "Materials/MaterialInterface.h"
#include "MIR/MIRModule.h"
#include "MIR/MIRValues.h"
#include "RenderUtils.h"

FMaterialModuleData& FMaterialModuleData::Get(MIR::FModule& Module)
{
	return Module.UserData().GetOrSetNew<FMaterialModuleData>();
}

const FMaterialModuleData& FMaterialModuleData::Get(const MIR::FModule& Module)
{
	const FMaterialModuleData* Data = Module.UserData().Get<FMaterialModuleData>();
	check(Data);
	return *Data;
}

FMaterialModuleData::FMaterialModuleData()
{
	FMaterialUniformTableData* const RootTableData = new FMaterialUniformTableData(*this, CompilationOutput.UniformTable);
	RootTableData->Index = 0;
	AllUniformTableData.Add(RootTableData);
}

bool FMaterialModuleData::IsMaterialPropertyUsed(EMaterialProperty Property) const
{
	return PropertyValues[Property] && !PropertyValues[Property]->EqualsConstant(FMaterialAttributeDefinitions::GetDefaultValue(Property));
}

bool FMaterialModuleData::IsFullyRough() const
{
	const MIR::FValue* Value = PropertyValues[MP_Roughness];
	return Value && Value->AreAllExactlyOne();
}

FMaterialShadingModelField FMaterialModuleParams::GetPlatformShadingModels() const
{
	if (PreviewExpression)
	{
		return MSM_Unlit;
	}
	FMaterialShadingModelField Result = ShadingModels;
	UMaterialInterface::FilterOutPlatformShadingModels(ShaderPlatform, Result);
	return Result;
}

FMaterialShadingModelField FMaterialModuleParams::GetSubstrateShadingModels() const
{
	// A material getting its shading models from its expressions uses all the declared ones, unfiltered: the material
	// rebuilds its ShadingModels field from the shading models of its graphs.
	// SUBSTRATE_TODO It would be better to use FMaterialModuleData::ShadingModelsFromCompilation gathered from the graph using static evaluation/switches but it is evaluated later.
	return !PreviewExpression && bIsShadingModelFromMaterialExpression ? ShadingModels : GetPlatformShadingModels();
}

void FMaterialModuleData::AddShadingModel(EMaterialShadingModel ShadingModel)
{
	ShadingModelsFromCompilation.AddShadingModel(ShadingModel);

	// Platforms without per-pixel shading model support compile a single permutation, so keep only one model.
	if (!AllowPerPixelShadingModels(ShaderPlatform) && ShadingModelsFromCompilation.CountShadingModels() > 1)
	{
		ShadingModelsFromCompilation = ShadingModelsFromCompilation.GetFirstShadingModel();
	}
}

FMaterialUniformTableData& FMaterialModuleData::GetRootUniformTableData()
{
	return AllUniformTableData[0];
}

FMaterialUniformTableData const& FMaterialModuleData::GetRootUniformTableData() const
{
	return AllUniformTableData[0];
}

FMaterialUniformTableData& FMaterialModuleData::GetUniformTableData(MIR::FUniformTableId InTable)
{
	return const_cast<FMaterialUniformTableData&>(static_cast<FMaterialModuleData const*>(this)->GetUniformTableData(InTable));
}

FMaterialUniformTableData const& FMaterialModuleData::GetUniformTableData(MIR::FUniformTableId InTable) const
{
	for (FMaterialUniformTableData const& TableData : AllUniformTableData)
	{
		if (TableData.GetTable() == InTable)
		{
			return TableData;
		}
	}
	checkf(false, TEXT("Uniform table %d has no table data."), InTable.Index);
	return GetRootUniformTableData();
}

FMaterialUniformTableData& FMaterialModuleData::BeginFunctionUniformTableData(MIR::FModule& InOutModule, MIR::FFunctionGraph const& InFunction, TUniquePtr<FMaterialUniformTableData> InTableData, MIR::FUniformTableId InTable)
{
	check(GetActiveUniformTableData().IsRoot());
	check(InTableData && InTableData->Index == INDEX_NONE);
	FMaterialUniformTableData& TableData = *InTableData;
	TableData.Index = AllUniformTableData.Num();
	TableData.Sources.Table = InTable;
	AllUniformTableData.Add(InTableData.Release());

	InOutModule.GetEntryPoint(InFunction.EntryPointIndex).UniformTable = InTable;
	ActiveUniformTableDataIndex = TableData.Index;
	return TableData;
}

void FMaterialModuleData::EndFunctionUniformTableData(MIR::FModule const& InModule, MIR::FFunctionGraph const& InFunction)
{
	check(!GetActiveUniformTableData().IsRoot() && InModule.GetEntryPoint(InFunction.EntryPointIndex).UniformTable == GetActiveUniformTableData().GetTable());
	ActiveUniformTableDataIndex = 0;
}

FMaterialUniformTableData const* FMaterialModuleData::FindUniformTableData(MIR::FValue const* InUniform) const
{
	for (FMaterialUniformTableData const& TableData : AllUniformTableData)
	{
		if (TableData.Sources.FindSource(InUniform))
		{
			return &TableData;
		}
	}
	return nullptr;
}

FMaterialUniformSource const* FMaterialModuleData::FindUniformSource(MIR::FValue const* InUniform) const
{
	FMaterialUniformTableData const* TableData = FindUniformTableData(InUniform);
	return TableData ? TableData->Sources.FindSource(InUniform) : nullptr;
}

namespace MaterialTranslation
{

void RequestMaterialPropertyPrecision(MIR::FValueRef Value, EMaterialProperty Property)
{
	// Precision must not propagate backwards onto uniforms.
	if (!Value.IsValid() || Value->HasFlags(MIR::EValueFlags::Uniform) || Property >= MP_MaterialAttributes)
	{
		return;
	}

	FMaterialAggregateAttribute const* AttributeInfo = MaterialAttributesAggregate::GetAttribute(Property);
	if (!AttributeInfo)
	{
		return;
	}

	switch (AttributeInfo->Precision)
	{
		case EMaterialAttributePrecision::Half:
			Value->PrecisionFlags |= MIR::EPrecisionFlags::HalfRequested;
			break;
		case EMaterialAttributePrecision::Full:
			Value->PrecisionFlags |= MIR::EPrecisionFlags::FullRequested;
			break;
		default:
			break;
	}
}

} // namespace MaterialTranslation

#endif // WITH_EDITOR
