// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/Translation/MaterialUniforms.h"

#if WITH_EDITOR

#include "Engine/Texture.h"
#include "Engine/TextureCollection.h"
#include "MaterialShared.h"
#include "Materials/MaterialInterface.h"
#include "Materials/MaterialParameterCollection.h"
#include "Materials/MaterialSharedInternal.h"
#include "Materials/Translation/MaterialTextureKindTranslation.h"
#include "Materials/Translation/MaterialFrontend.h"
#include "Materials/Translation/MaterialModuleData.h"
#include "MIR/MIRExtern.h"
#include "MIR/MIRModule.h"
#include "MIR/MIRModuleAnalyzer.h"
#include "MIR/MIRUtils.h"
#include "MIR/MIRValues.h"
#include "Shader/ShaderTypes.h"

uint32 GetTypeHash(const FMaterialUniformSource& Source)
{
	uint32 Hash = HashCombineFast(GetTypeHash(Source.Type), GetTypeHash(Source.ParameterInfo));
	Hash = HashCombineFast(Hash, PointerHash(Source.DefaultValue));
	Hash = HashCombineFast(Hash, GetTypeHash((uint8)Source.ParameterType));
	Hash = HashCombineFast(Hash, PointerHash(Source.DefaultObject));
	Hash = HashCombineFast(Hash, GetTypeHash((uint8)Source.Kind));
	Hash = HashCombineFast(Hash, PointerHash(Source.Owner));
	Hash = HashCombineFast(Hash, GetTypeHash(Source.Id));
	Hash = HashCombineFast(Hash, GetTypeHash(Source.Element));
	return Hash;
}

void FMaterialUniformSources::Add(const FMaterialUniformSource& Source, MIR::FValue* Uniform, EMaterialSamplerType SamplerType)
{
	Uniforms.Add(Source, Uniform);
	Sources.Add(Uniform, Source);
	if (SamplerType != SAMPLERTYPE_MAX)
	{
		SamplerTypes.Add(Uniform, SamplerType);
	}
}

EMaterialSamplerType FMaterialUniformSources::GetSamplerType(const MIR::FValue* Uniform) const
{
	const EMaterialSamplerType* SamplerType = SamplerTypes.Find(Uniform);
	return SamplerType ? *SamplerType : SAMPLERTYPE_MAX;
}

MIR::FPrimitiveUniformId FMaterialUniformSources::FindDeclaredPrimitive(const FMaterialUniformSource& Source) const
{
	const int32* Index = DeclaredUniforms.Find(Source);
	return { Table, Index ? *Index : INDEX_NONE };
}

MIR::FTextureUniformId FMaterialUniformSources::FindDeclaredTexture(const FMaterialUniformSource& Source) const
{
	const int32* Index = DeclaredUniforms.Find(Source);
	return { Table, Index ? *Index : INDEX_NONE };
}

void FMaterialUniformSources::AddDeclared(const FMaterialUniformSource& Source, MIR::FPrimitiveUniformId Uniform)
{
	checkf(Uniform.Table == Table, TEXT("A uniform of uniform table %d is declared in the sources of uniform table %d."), Uniform.Table.Index, Table.Index);
	DeclaredUniforms.Add(Source, Uniform.Index);
	DeclaredPrimitiveSources.Add(Uniform.Index, Source);
}

void FMaterialUniformSources::AddDeclared(const FMaterialUniformSource& Source, MIR::FTextureUniformId Uniform)
{
	checkf(Uniform.Table == Table, TEXT("A uniform of uniform table %d is declared in the sources of uniform table %d."), Uniform.Table.Index, Table.Index);
	DeclaredUniforms.Add(Source, Uniform.Index);
	DeclaredTextureSources.Add(Uniform.Index, Source);
}

const FMaterialUniformSource& FMaterialUniformSources::GetSource(const MIR::FPrimitiveUniform& Uniform, MIR::FPrimitiveUniformId Id) const
{
	check(Id.Table == Table);
	return Uniform.Ref ? Sources.FindChecked(Uniform.Ref) : DeclaredPrimitiveSources.FindChecked(Id.Index);
}

const FMaterialUniformSource& FMaterialUniformSources::GetSource(const MIR::FTextureUniform& Uniform, MIR::FTextureUniformId Id) const
{
	check(Id.Table == Table);
	return Uniform.Ref ? Sources.FindChecked(Uniform.Ref) : DeclaredTextureSources.FindChecked(Id.Index);
}

int32 FMaterialUniformSources::GetTextureRow(MIR::FTextureUniformId Uniform) const
{
	checkf(!Uniform.IsValid() || Uniform.Table == Table, TEXT("The row of a texture of uniform table %d is looked up in the sources of uniform table %d."), Uniform.Table.Index, Table.Index);
	return TextureRows.IsValidIndex(Uniform.Index) ? TextureRows[Uniform.Index] : INDEX_NONE;
}

void FMaterialUniformSources::SetTextureRow(MIR::FTextureUniformId Uniform, int32 Row)
{
	check(Uniform.Table == Table);
	while (TextureRows.Num() <= Uniform.Index)
	{
		TextureRows.Add(INDEX_NONE);
	}
	TextureRows[Uniform.Index] = Row;
}

namespace MaterialTranslation
{

// Maps built-in texture types to their material parameter representation.
static EMaterialTextureParameterType TextureTypeToParameterType(MIR::FType Type)
{
	switch (Type.GetKind())
	{
		case MIR::ETypeKind::Texture2D: return EMaterialTextureParameterType::Standard2D;
		case MIR::ETypeKind::Texture2DArray: return EMaterialTextureParameterType::Array2D;
		case MIR::ETypeKind::TextureCube: return EMaterialTextureParameterType::Cube;
		case MIR::ETypeKind::TextureCubeArray: return EMaterialTextureParameterType::ArrayCube;
		case MIR::ETypeKind::Texture3D: return EMaterialTextureParameterType::Volume;
		case MIR::ETypeKind::SparseVolumeTexture: return EMaterialTextureParameterType::SparseVolume;
		default: UE_MIR_UNREACHABLE();
	}
}

static EShaderFrequencyMask GetShaderFrequencyMask(MIR::EStageMask Stages)
{
	EShaderFrequencyMask Mask = 0;
	if (EnumHasAnyFlags(Stages, MIR::EStageMask::Vertex))
	{
		Mask |= static_cast<EShaderFrequencyMask>(1u << SF_Vertex);
	}
	if (EnumHasAnyFlags(Stages, MIR::EStageMask::Pixel))
	{
		Mask |= static_cast<EShaderFrequencyMask>(1u << SF_Pixel);
	}
	if (EnumHasAnyFlags(Stages, MIR::EStageMask::Compute))
	{
		Mask |= static_cast<EShaderFrequencyMask>(1u << SF_Compute);
	}
	return Mask;
}

// Returns the uniform analysis allocated for a texture or texture collection uniform value.
static MIR::FTextureUniformId GetTextureUniformId(const MIR::FValue* Uniform)
{
	if (const MIR::FTextureUniformRef* Texture = Uniform->As<MIR::FTextureUniformRef>())
	{
		return Texture->Analysis_Uniform;
	}
	return Uniform->As<MIR::FTextureCollectionUniformRef>()->Analysis_Uniform;
}

// Returns the kind of numeric material parameter holding a value of the given type, None if no kind does.
static EMaterialParameterType GetNumericParameterType(MIR::FType Type)
{
	if (Type == MIR::FType::MakeFloatScalar())
	{
		return EMaterialParameterType::Scalar;
	}
	if (Type == MIR::FType::MakeFloatVector(4))
	{
		return EMaterialParameterType::Vector;
	}
	if (Type == MIR::FType::MakeDoubleVector(4))
	{
		return EMaterialParameterType::DoubleVector;
	}
	if (Type == MIR::FType::MakeBoolScalar())
	{
		return EMaterialParameterType::StaticSwitch;
	}
	return EMaterialParameterType::None;
}

static const MIR::FConstant* GetConstantComponent(const MIR::FValue* Constant, int32 Index)
{
	if (const MIR::FConstant* Scalar = MIR::As<MIR::FConstant>(Constant))
	{
		check(Index == 0);
		return Scalar;
	}
	else
	{
		return MIR::As<MIR::FConstant>(MIR::As<MIR::FComposite>(Constant)->GetComponents()[Index]);
	}
}

static UE::Shader::FValue ConstantToShaderValue(const MIR::FValue* Constant)
{
	UE::Shader::FValue ShaderValue;
	ShaderValue.Type = Constant->Type.ToValueType();

	MIR::FPrimitive PrimitiveType = Constant->Type.GetPrimitive();
	for (int i = 0, NumComponents = PrimitiveType.NumComponents(); i < NumComponents; ++i)
	{
		switch (PrimitiveType.ScalarKind)
		{
			case MIR::EScalarKind::Boolean: ShaderValue.Component.Add(GetConstantComponent(Constant, i)->Boolean); break;
			case MIR::EScalarKind::Integer: ShaderValue.Component.Add((int)GetConstantComponent(Constant, i)->Integer); break;
			case MIR::EScalarKind::Float:   ShaderValue.Component.Add(GetConstantComponent(Constant, i)->Float); break;
			case MIR::EScalarKind::Double:  ShaderValue.Component.Add(GetConstantComponent(Constant, i)->Double); break;
		}
	}

	return ShaderValue;
}

// Fills the material uniform table of a table data from the MIR uniform table it is for.
// The root table data fills the one of the compilation output.
struct FMaterialUniformTableBuilder
{
	MIR::FModule& Module;
	FMaterialFrontend& Frontend;
	FMaterialModuleData& ModuleData;
	FMaterialUniformTableData& TableData;
	FMaterialUniformSources& UniformSources;
	FMaterialUniformTable& Table;

	// Maps default values to their offset in the default values of the table.
	TMap<UE::Shader::FValue, uint32> DefaultValueOffsets;

	// Maps the id of a virtual texture stack to its index in the table.
	TMap<int32, int32> VirtualTextureStackIndices;

	// The textures nothing samples that have a row for the values read from them.
	TSet<const MIR::FValue*> ValueTextures;

	FMaterialUniformTableBuilder(MIR::FModule& InModule, FMaterialFrontend& InFrontend, FMaterialUniformTableData& InTableData)
		: Module(InModule)
		, Frontend(InFrontend)
		, ModuleData(FMaterialModuleData::Get(InModule))
		, TableData(InTableData)
		, UniformSources(InTableData.Sources)
		, Table(InTableData.GetUniformTable())
	{
	}

	// A texture is reported once for itself and once for each value read from it: the frontend drops the repeated errors.
	void ReportError(const MIR::FValue* Uniform, FStringView Message)
	{
		Frontend.AddError(Frontend.FindSource(Uniform), Message);
	}

	template <typename RowType>
	static void SetRow(TMemoryImageArray<RowType>& Rows, int32 Index, const RowType& Row)
	{
		if (Rows.Num() <= Index)
		{
			Rows.SetNum(Index + 1);
		}
		Rows[Index] = Row;
	}

	// Returns the row of the texture the source is of, INDEX_NONE when it failed to resolve.
	int32 GetOwnerRow(const FMaterialUniformSource& Source) const
	{
		return UniformSources.GetTextureRow(GetTextureUniformId(Source.Owner));
	}

	void AddNumericParameter(const MIR::FPrimitiveUniform& Uniform, const FMaterialUniformSource& Source)
	{
		// TODO: By the way material parameters work we are confined to only a very limited set of types that we could potentially support.
		//       We should rework the parameter system to accept any primitive type: for example, we should split parameters into "primitive" parameters
		//       and all other "object" (e.g. texture) parameters. Then make primitive parameter be of any primitive type.
		// The source names the kind of parameter when it is not the one matching the type, like a toon profile, a float.
		const EMaterialParameterType ParameterType = Source.ParameterType != EMaterialParameterType::None ? Source.ParameterType : GetNumericParameterType(Uniform.Type);
		if (ParameterType == EMaterialParameterType::None)
		{
			ReportError(Uniform.Ref, FString::Printf(TEXT("Material parameters can currently only be of these types: float, float4, double4 or bool. Specified type is '%s'."), *Uniform.Type.GetSpelling()));
			return;
		}

		checkf(Source.DefaultValue, TEXT("The uniform reads no source the material frontend registered, declare it through FMaterialEmitter."));
		const UE::Shader::FValue DefaultValue = ConstantToShaderValue(Source.DefaultValue);
		uint32 DefaultValueOffset = 0;
		if (!MIR::Find(DefaultValueOffsets, DefaultValue, DefaultValueOffset))
		{
			DefaultValueOffset = Table.AddDefaultParameterValue(DefaultValue);
			DefaultValueOffsets.Add(DefaultValue, DefaultValueOffset);
		}

		const int32 ParameterIndex = Table.FindOrAddNumericParameter(ParameterType, Source.ParameterInfo, DefaultValueOffset);
		Table.NumericParameterSlots.Add({
			.ParameterIndex = IntCastChecked<uint16>(ParameterIndex),
			.BufferOffset = IntCastChecked<uint16>(Uniform.Location),
			.ComponentCount = IntCastChecked<uint16>(Uniform.NumComponents)
		});

		// The offsets the insights show are the ones of the material buffer.
		if (TableData.IsRoot())
		{
			Frontend.OnUniformParameterAllocated(Source.ParameterInfo.Name, Uniform.Location, Uniform.Type.GetPrimitive().ScalarKind, Uniform.NumComponents);
		}
	}

	void AddTextureValue(const MIR::FPrimitiveUniform& Uniform, const FMaterialUniformSource& Source)
	{
		const MIR::FTextureUniformRef* Texture = Source.Owner->As<MIR::FTextureUniformRef>();
		const int32 TextureIndex = TableData.ResolveTextureIndex(Texture->Texture);
		if (TextureIndex == INDEX_NONE)
		{
			ReportError(Uniform.Ref, FString::Printf(TEXT("Could not resolve referenced texture '%s'."), *GetNameSafe(Texture->Texture)));
			return;
		}

		// A texture a value is read from is one of the textures of the material, also when nothing samples it. Among the
		// textures of a user type, only the virtual ones have rows.
		const bool bHasRows = !Texture->Type.IsUserType() || MaterialTranslation::IsTextureKindTexture(Texture->Type);
		if (bHasRows && !Texture->Analysis_Uniform.IsValid() && !ValueTextures.Contains(Texture))
		{
			ValueTextures.Add(Texture);
			AddTextureRow(Texture, INDEX_NONE, Uniform.Stages, UniformSources.GetSource(Texture));
		}

		FMaterialTextureValueInfo& TextureValue = Table.TextureValues.AddDefaulted_GetRef();
		TextureValue.ParameterInfo = UniformSources.GetSource(Texture).ParameterInfo;
		TextureValue.TextureIndex = TextureIndex;
		TextureValue.BufferOffset = IntCastChecked<uint16>(Uniform.Location);
		TextureValue.ComponentCount = IntCastChecked<uint8>(Uniform.NumComponents);
		TextureValue.Element = IntCastChecked<uint8>(Source.Element);
		TextureValue.bDouble = Uniform.Type.GetPrimitive().IsDouble();
		switch (Source.Kind)
		{
			case EMaterialUniformSourceKind::TextureSize: TextureValue.Value = EMaterialTextureValue::Size; break;
			case EMaterialUniformSourceKind::TexelSize: TextureValue.Value = EMaterialTextureValue::TexelSize; break;
			case EMaterialUniformSourceKind::RuntimeVirtualTextureUniform: TextureValue.Value = EMaterialTextureValue::RuntimeVirtualTextureUniform; break;
			default: UE_MIR_UNREACHABLE();
		}
	}

	// SourceIndex is the row of the table the value is of.
	void AddUniformValue(const MIR::FPrimitiveUniform& Uniform, EMaterialUniformValue Value, int32 SourceIndex, int32 Element)
	{
		// The owner of the value has no row when it failed to resolve, which is reported.
		if (SourceIndex == INDEX_NONE)
		{
			return;
		}

		checkf(Uniform.NumComponents == 4, TEXT("A packed uniform is written as a whole vector."));

		FMaterialUniformValueInfo& UniformValue = Table.UniformValues.AddDefaulted_GetRef();
		UniformValue.Value = Value;
		UniformValue.Element = IntCastChecked<uint8>(Element);
		UniformValue.SourceIndex = IntCastChecked<uint16>(SourceIndex);
		UniformValue.BufferOffset = IntCastChecked<uint16>(Uniform.Location);
	}

	void AddPrimitive(const MIR::FPrimitiveUniform& Uniform, const FMaterialUniformSource& Source)
	{
		switch (Source.Kind)
		{
			case EMaterialUniformSourceKind::Parameter:
				AddNumericParameter(Uniform, Source);
				break;

			case EMaterialUniformSourceKind::TextureSize:
			case EMaterialUniformSourceKind::TexelSize:
			case EMaterialUniformSourceKind::RuntimeVirtualTextureUniform:
				AddTextureValue(Uniform, Source);
				break;

			case EMaterialUniformSourceKind::VirtualTexture:
				AddUniformValue(Uniform, EMaterialUniformValue::VirtualTexture, GetOwnerRow(Source), 0);
				break;

			case EMaterialUniformSourceKind::VirtualTexturePageTable:
				AddUniformValue(Uniform, EMaterialUniformValue::VirtualTexturePageTable, VirtualTextureStackIndices.FindChecked(Source.Id), Source.Element);
				break;

			case EMaterialUniformSourceKind::SparseVolumeTexture:
				AddUniformValue(Uniform, EMaterialUniformValue::SparseVolumeTexture, GetOwnerRow(Source), Source.Element);
				break;

			case EMaterialUniformSourceKind::VirtualTextureCollection:
				AddUniformValue(Uniform, EMaterialUniformValue::VirtualTextureCollection, GetOwnerRow(Source), Source.Element);
				break;

			case EMaterialUniformSourceKind::MaterialCacheTag:
				AddUniformValue(Uniform, EMaterialUniformValue::MaterialCacheTag, Source.Id, 0);
				break;

			case EMaterialUniformSourceKind::MaterialCacheField:
				AddUniformValue(Uniform, EMaterialUniformValue::MaterialCacheField, Source.Id, Source.Element);
				break;

			case EMaterialUniformSourceKind::MaterialLayerSlotTable:
				AddUniformValue(Uniform, EMaterialUniformValue::MaterialLayerSlotTable, 0, Source.Element);
				break;
		}
	}

	void AddTexture(MIR::FTextureUniformId Id, const MIR::FTextureUniform& Uniform, const FMaterialUniformSource& Source)
	{
		// The textures of a material cache tag are bound by its stack.
		if (Source.Kind == EMaterialUniformSourceKind::MaterialCacheTag)
		{
			FMaterialCacheTagStack& Stack = Table.MaterialCacheTagStacks[Source.Id];
			Stack.bHasResources = true;
			Stack.ShaderFrequencyMask = GetShaderFrequencyMask(Uniform.Stages);
			return;
		}

		const int32 Row = AddTextureRow(Uniform.Ref->As<MIR::FTextureUniformRef>(), Uniform.Index, Uniform.Stages, Source);
		if (Row != INDEX_NONE)
		{
			UniformSources.SetTextureRow(Id, Row);
		}
	}

	// Adds the row of a texture: the given one among the rows of its type, or the next one when Index is INDEX_NONE or
	// the type shares its rows. Returns the row, INDEX_NONE when the texture failed to resolve.
	int32 AddTextureRow(const MIR::FTextureUniformRef* Ref, int32 Index, MIR::EStageMask Stages, const FMaterialUniformSource& Source)
	{
		const EShaderFrequencyMask ShaderFrequencyMask = GetShaderFrequencyMask(Stages);
		const int32 TextureIndex = TableData.ResolveTextureIndex(Ref->Texture);
		if (TextureIndex == INDEX_NONE)
		{
			ReportError(Ref, FString::Printf(TEXT("Could not resolve referenced texture '%s'."), *GetNameSafe(Ref->Texture)));
			return INDEX_NONE;
		}

		if (Ref->Type.Is(MIR::ETypeKind::TextureExternal))
		{
			FMaterialExternalTextureParameterInfo ExternalTexture
			{
				.ExternalTextureGuid = CastChecked<UTexture>(Ref->Texture)->GetExternalTextureGuid(),
				.SourceTextureIndex = TextureIndex,
			};
			ExternalTexture.ShaderFrequencyMask = ShaderFrequencyMask;
			const int32 Row = Index != INDEX_NONE ? Index : Table.ExternalTextureParameters.Num();
			SetRow(Table.ExternalTextureParameters, Row, ExternalTexture);
			return Row;
		}

		FMaterialTextureParameterInfo Texture
		{
			.ParameterInfo            = Source.ParameterInfo,
			.TextureIndex             = TextureIndex,
			.SamplerSource            = SSM_FromTextureAsset,
			.bResolvedHalfPrecision   = IsLDRSamplerType(UniformSources.GetSamplerType(Ref)) && !IsHDRTexture(Cast<UTexture>(Ref->Texture)),
		};
		Texture.ShaderFrequencyMask = ShaderFrequencyMask;

		// Streaming and runtime virtual textures are of different types and share their rows.
		if (MaterialTranslation::IsTextureKindTexture(Ref->Type))
		{
			// Only a runtime virtual texture knows the layer of its stack a texture is.
			const bool bPreallocatedLayer = Source.Element != INDEX_NONE && !Ref->Texture->IsA<UTexture>();
			Texture.VirtualTextureLayerIndex = bPreallocatedLayer ? IntCastChecked<uint8>(Source.Element) : UINT8_MAX;

			return Table.TextureParameters[(uint32)EMaterialTextureParameterType::Virtual].Add(Texture);
		}

		// The element type the texture is declared with must match the precision its reads resolved to.
		if (Ref->Analysis_ReadPrecision != MIR::ETextureUniformPrecision::Unresolved)
		{
			Texture.bResolvedHalfPrecision = Ref->Analysis_ReadPrecision == MIR::ETextureUniformPrecision::Half;
		}

		TMemoryImageArray<FMaterialTextureParameterInfo>& Textures = Table.TextureParameters[(uint32)TextureTypeToParameterType(Ref->Type)];
		const int32 Row = Index != INDEX_NONE ? Index : Textures.Num();
		SetRow(Textures, Row, Texture);
		return Row;
	}

	void AddTextureCollection(MIR::FTextureUniformId Id, const MIR::FTextureUniform& Uniform, const FMaterialUniformSource& Source)
	{
		UTextureCollection* Collection = Uniform.Ref->As<MIR::FTextureCollectionUniformRef>()->TextureCollection;
		const int32 TextureCollectionIndex = TableData.ResolveTextureCollectionIndex(Collection);
		if (TextureCollectionIndex == INDEX_NONE)
		{
			ReportError(Uniform.Ref, FString::Printf(TEXT("Could not resolve referenced texture collection '%s'."), *GetNameSafe(Collection)));
			return;
		}

		FMaterialTextureCollectionParameterInfo TextureCollection;
		TextureCollection.ParameterInfo = Source.ParameterInfo;
		TextureCollection.TextureCollectionIndex = TextureCollectionIndex;
		TextureCollection.bIsVirtualCollection = MaterialTranslation::IsTextureKindCollection(Uniform.Type);
		TextureCollection.ShaderFrequencyMask = GetShaderFrequencyMask(Uniform.Stages);

		// Bindless and virtual collections are of different types and share their rows.
		UniformSources.SetTextureRow(Id, Table.TextureCollectionParameters.Add(TextureCollection));
	}

	// Uniform is the page table of the stack.
	void AddVirtualTextureStack(MIR::FTextureUniformId Id, const MIR::FTextureUniform& Uniform, const FMaterialUniformSource& Source)
	{
		TArray<const MIR::FValue*, TInlineAllocator<VIRTUALTEXTURE_SPACE_MAXLAYERS>> Layers;
		int32 PreallocatedStackTextureIndex = INDEX_NONE;
		MaterialTranslation::GetTextureKindTranslator().GetStackLayout(Module, Source.Id, Layers, PreallocatedStackTextureIndex);

		FMaterialVirtualTextureStack Stack(PreallocatedStackTextureIndex);
		for (int32 LayerIndex = 0; LayerIndex < Layers.Num(); ++LayerIndex)
		{
			const int32 TextureRow = Layers[LayerIndex] ? UniformSources.GetTextureRow(GetTextureUniformId(Layers[LayerIndex])) : INDEX_NONE;
			if (TextureRow != INDEX_NONE)
			{
				Stack.SetLayer(LayerIndex, TextureRow);
			}
		}
		Stack.ShaderFrequencyMask = GetShaderFrequencyMask(Uniform.Stages);

		const int32 StackIndex = Table.VTStacks.Add(Stack);
		VirtualTextureStackIndices.Add(Source.Id, StackIndex);
		UniformSources.SetTextureRow(Id, StackIndex);
	}

	void Build(const MIR::FModuleAnalysisResult& Analysis)
	{
		const MIR::FUniformTable& UniformTable = Module.GetUniformTable(UniformSources.Table);
		const UE::Shader::FPreshaderData& Preshader = Analysis.UniformTables[UniformSources.Table.Index].Preshader;

		// The stacks of the material cache are the ones of the module whether or not their uniforms are read.
		TArray<FGuid> MaterialCacheTags;
		TArray<FMaterialParameterInfo> MaterialCacheFieldParameters;
		if (TableData.IsRoot())
		{
			MaterialTranslation::GetTextureKindTranslator().GetMaterialCacheStacks(Module, MaterialCacheTags, MaterialCacheFieldParameters);
		}
		for (const FGuid& Tag : MaterialCacheTags)
		{
			FMaterialCacheTagStack& Stack = Table.MaterialCacheTagStacks.AddDefaulted_GetRef();
			Stack.TagGuid = Tag;
			Stack.ShaderFrequencyMask = EShaderFrequencyMask();
		}
		for (const FMaterialParameterInfo& FieldParameter : MaterialCacheFieldParameters)
		{
			FMaterialCacheFieldStack& Stack = Table.MaterialCacheFieldStacks.AddDefaulted_GetRef();
			Stack.ParameterInfo = FHashedMaterialParameterInfo(FieldParameter);
			Stack.ShaderFrequencyMask = EShaderFrequencyMask();
		}

		// The rows of the primitive uniforms index the ones of the textures, and a stack the ones of its layers.
		TArray<MIR::FTextureUniformId, TInlineAllocator<8>> PageTables;
		for (int32 Index = 0; Index < UniformTable.Textures.Num(); ++Index)
		{
			const MIR::FTextureUniformId Id{ UniformSources.Table, Index };
			const MIR::FTextureUniform& Uniform = UniformTable.Textures[Index];
			const FMaterialUniformSource& Source = UniformSources.GetSource(Uniform, Id);
			if (Source.Kind == EMaterialUniformSourceKind::VirtualTexturePageTable)
			{
				PageTables.Add(Id);
			}
			else if (Uniform.Ref && Uniform.Ref->As<MIR::FTextureCollectionUniformRef>())
			{
				AddTextureCollection(Id, Uniform, Source);
			}
			else
			{
				AddTexture(Id, Uniform, Source);
			}
		}

		for (const MIR::FTextureUniformId Id : PageTables)
		{
			const MIR::FTextureUniform& Uniform = UniformTable.Textures[Id.Index];
			AddVirtualTextureStack(Id, Uniform, UniformSources.GetSource(Uniform, Id));
		}

		for (int32 Index = 0; Index < UniformTable.Primitives.Num(); ++Index)
		{
			const MIR::FPrimitiveUniform& Uniform = UniformTable.Primitives[Index];
			AddPrimitive(Uniform, UniformSources.GetSource(Uniform, { UniformSources.Table, Index }));
		}

		Table.NumPrimitiveFloat4s = UniformTable.NumFloat4s;
		Table.NumHalfHeadFloat4s = IntCastChecked<uint16>(UniformTable.NumHalfHeadFloat4s);
		Table.NumHalfTailFloat4s = IntCastChecked<uint16>(UniformTable.NumHalfTailFloat4s);

		if (!Preshader.Data.IsEmpty())
		{
			check(Preshader.bPreshader2 && Preshader.Names.IsEmpty());
			Table.PreshaderData.bPreshader2 = true;
			Table.PreshaderData.Data.Append(Preshader.Data);
		}
		Table.PreshaderData.Preshader2TemporarySize = Preshader.Preshader2TemporarySize;

		if (TableData.IsRoot())
		{
			ModuleData.CompilationOutput.bUsesUniformTable = true;
		}
	}
};


static FMaterialUniformSource MakePackedUniformSource(EMaterialUniformSourceKind Kind, const MIR::FValue* Owner, int32 Id, int32 Element)
{
	return { .Type = MIR::FType::MakeIntVector(4), .Kind = Kind, .Owner = Owner, .Id = Id, .Element = Element };
}

MIR::FPrimitiveUniformId ReadPackedUniform(MIR::FExternAnalysisContext& Context, EMaterialUniformSourceKind Kind, const MIR::FValue* Owner, int32 Id, int32 Element)
{
	const FMaterialUniformSource Source = MakePackedUniformSource(Kind, Owner, Id, Element);
	FMaterialUniformSources& UniformSources = GetMaterialUniformTableData(Context).Sources;
	MIR::FPrimitiveUniformId Uniform = UniformSources.FindDeclaredPrimitive(Source);
	if (Uniform.IsValid())
	{
		Context.ReadUniform(Uniform);
	}
	else
	{
		Uniform = Context.PrimitiveUniform(Source.Type);
		UniformSources.AddDeclared(Source, Uniform);
	}
	return Uniform;
}

MIR::FPrimitiveUniformId GetPackedUniform(MIR::FExternPrinterHLSL const& InPrinter, EMaterialUniformSourceKind Kind, const MIR::FValue* Owner, int32 Id, int32 Element)
{
	const MIR::FPrimitiveUniformId Uniform = GetMaterialUniformTableData(InPrinter).Sources.FindDeclaredPrimitive(MakePackedUniformSource(Kind, Owner, Id, Element));
	check(Uniform.IsValid());
	return Uniform;
}

MIR::FTextureUniformId ReadTextureUniform(MIR::FExternAnalysisContext& Context, MIR::FType Type, EMaterialUniformSourceKind Kind, int32 Id)
{
	const FMaterialUniformSource Source{ .Type = Type, .Kind = Kind, .Id = Id };
	FMaterialUniformSources& UniformSources = GetMaterialUniformTableData(Context).Sources;
	MIR::FTextureUniformId Uniform = UniformSources.FindDeclaredTexture(Source);
	if (Uniform.IsValid())
	{
		Context.ReadUniform(Uniform);
	}
	else
	{
		Uniform = Context.TextureUniform(Type);
		UniformSources.AddDeclared(Source, Uniform);
	}
	return Uniform;
}

int32 GetTextureRow(MIR::FExternPrinterHLSL const& InPrinter, MIR::FType Type, EMaterialUniformSourceKind Kind, int32 Id)
{
	const FMaterialUniformSources& UniformSources = GetMaterialUniformTableData(InPrinter).Sources;
	const int32 Row = UniformSources.GetTextureRow(UniformSources.FindDeclaredTexture({ .Type = Type, .Kind = Kind, .Id = Id }));
	check(Row != INDEX_NONE);
	return Row;
}

int32 GetTextureRow(const MIR::FModule& Module, const MIR::FValue* TextureUniform)
{
	// The id of the texture names its table, whose table data has the row.
	const MIR::FTextureUniformId Uniform = GetTextureUniformId(TextureUniform);
	const int32 Row = FMaterialModuleData::Get(Module).GetUniformTableData(Uniform.Table).Sources.GetTextureRow(Uniform);
	check(Row != INDEX_NONE);
	return Row;
}

// Reports the uniforms a table data declared that the code of another table reads.
// The analysis allocates a uniform in the table of the entry points reading it, and reports one
// read by entry points of different tables, so such a uniform is in the other table only.
// Returns whether there is none.
static bool CheckUniformTables(MIR::FModule const& InModule, FMaterialFrontend& InOutFrontend)
{
	FMaterialModuleData const& ModuleData = FMaterialModuleData::Get(InModule);
	bool bInTable = true;
	for (FMaterialUniformTableData const& TableData : ModuleData.GetAllUniformTableData())
	{
		auto CheckRef = [&TableData, &InOutFrontend, &bInTable](MIR::FValue const* InRef)
		{
			if (!InRef || TableData.Sources.FindSource(InRef))
			{
				return;
			}
			const FString Name = InOutFrontend.GetUniformName(InRef);
			const FString Parameter = Name.IsEmpty() ? FString(TEXT("A parameter")) : FString::Printf(TEXT("Parameter '%s'"), *Name);
			InOutFrontend.AddError(InOutFrontend.FindSource(InRef), FString::Printf(TEXT("%s is read outside the code that declares it."), *Parameter));
			bInTable = false;
		};

		MIR::FUniformTable const& UniformTable = InModule.GetUniformTable(TableData.GetTable());
		for (MIR::FPrimitiveUniform const& Uniform : UniformTable.Primitives)
		{
			CheckRef(Uniform.Ref);
		}
		for (MIR::FTextureUniform const& Uniform : UniformTable.Textures)
		{
			CheckRef(Uniform.Ref);
		}
	}
	return bInTable;
}

void RegisterMaterialUniforms(MIR::FModule& Module, const MIR::FModuleAnalysisResult& Analysis, FMaterialFrontend& Frontend)
{
	if (!CheckUniformTables(Module, Frontend))
	{
		return;
	}

	// Each table data fills its own table, as the ids and rows of its uniforms are its own.
	FMaterialModuleData& ModuleData = FMaterialModuleData::Get(Module);
	for (FMaterialUniformTableData& TableData : ModuleData.GetAllUniformTableData())
	{
		FMaterialUniformTableBuilder Builder(Module, Frontend, TableData);
		Builder.Build(Analysis);
	}
}

void RegisterMaterialParameterCollections(MIR::FModule& Module)
{
	FMaterialModuleData& ModuleData = FMaterialModuleData::Get(Module);
	FMaterialUniformTable& UniformTable = ModuleData.CompilationOutput.UniformTable;

	UniformTable.ParameterCollections.Empty(ModuleData.ParameterCollections.Num());
	for (const UMaterialParameterCollection* Collection : ModuleData.ParameterCollections)
	{
		UniformTable.ParameterCollections.Add(Collection->StateId);
	}
}

} // namespace MaterialTranslation

#endif // WITH_EDITOR
