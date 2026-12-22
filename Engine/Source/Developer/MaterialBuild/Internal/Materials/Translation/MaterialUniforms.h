// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#if WITH_EDITOR

#include "Containers/Array.h"
#include "Containers/Map.h"
#include "Containers/StringView.h"
#include "CoreTypes.h"
#include "Engine/TextureDefines.h"
#include "Materials/MaterialParameters.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialReferencedTextures.h"
#include "MIR/MIRCommon.h"
#include "MIR/MIRTypes.h"
#include "MIR/MIRUniforms.h"
#include "Misc/Optional.h"
#include "Templates/UniquePtr.h"

#define UE_API MATERIALBUILD_API

class FMaterialFrontend;
class FMaterialUniformTable;
class UObject;
class UTextureCollection;
struct FMaterialModuleData;
struct FMaterialTableResourceRead;

namespace MIR
{
	class FModule;
	struct FExternAnalysisContext;
	struct FExternPrinterHLSL;
	struct FModuleAnalysisResult;
	struct FValue;
}

// The part of the preshader buffer a float4 slot is in. A slot index is relative to its region.
enum class EMaterialPreshaderRegion : uint8
{
	Full,
	HalfHead,
	HalfTail,
};

// The resources VT, virtual collections and sparse volume textures print.
// The index is the row of the virtual texture, stack, collection or sparse volume texture in the uniform table.
// The uniforms the renderer packs for them are primitive uniforms of the table, printed like any other.
enum class EMaterialTableResource : uint8
{
	VirtualTexturePhysical, VirtualTexturePhysicalSampler,
	VirtualTexturePageTable0, VirtualTexturePageTable1, VirtualTexturePageTableIndirection,
	VirtualTextureCollection, VirtualTextureCollectionPageTable, VirtualTextureCollectionPhysical,
	VirtualTextureCollectionSampler,
	SparseVolumeTexturePageTable, SparseVolumeTexturePhysicalA, SparseVolumeTexturePhysicalB,
	SparseVolumeTexturePhysicalSampler,
};

// What provides the value of a uniform of a material.
struct FMaterialUniformSource
{
	MIR::FType Type;

	// The parameter the value is read from, with its owner (a material layer or blend, none for global parameters).
	// The name is None for a texture or texture collection no parameter overrides, and for a source that is no parameter.
	FMaterialParameterInfo ParameterInfo;

	// Numeric parameter: its default value, a constant.
	const MIR::FValue* DefaultValue = nullptr;

	// Numeric parameter: the kind of material parameter it is, None for the kind matching Type.
	EMaterialParameterType ParameterType = EMaterialParameterType::None;

	// Texture or texture collection: the object bound by default.
	UObject* DefaultObject = nullptr;

	// A source that is no parameter: the uniform value it is of, or the id of the stack it is of.
	EMaterialUniformSourceKind Kind = EMaterialUniformSourceKind::Parameter;
	const MIR::FValue* Owner = nullptr;
	int32 Id = 0;

	// Which of the vectors of the source the uniform holds, or which of the uniforms declared for DefaultObject it is.
	int32 Element = 0;

	bool operator==(const FMaterialUniformSource& Other) const = default;

	friend uint32 GetTypeHash(const FMaterialUniformSource& Source);
};

// The uniforms a table data declares and what each one reads.
// Uniform ids are only unique within their uniform table, so each table data has its own sources.
struct FMaterialUniformSources
{
	// The uniform table of the module the uniforms are declared on.
	MIR::FUniformTableId Table;

	// Returns the uniform value emitted for Source, null if none was.
	MIR::FValue* FindUniform(const FMaterialUniformSource& Source) const { return Uniforms.FindRef(Source); }

	// Records Uniform as the uniform value emitted for Source. SamplerType is the sampler type a texture is declared with.
	void Add(const FMaterialUniformSource& Source, MIR::FValue* Uniform, EMaterialSamplerType SamplerType = SAMPLERTYPE_MAX);

	// Returns the source of a uniform value, null if it has none.
	const FMaterialUniformSource* FindSource(const MIR::FValue* Uniform) const { return Sources.Find(Uniform); }

	// Returns the source of a uniform value, which must have one.
	const FMaterialUniformSource& GetSource(const MIR::FValue* Uniform) const { return Sources.FindChecked(Uniform); }

	// Returns the sampler type the texture Uniform was first declared with, SAMPLERTYPE_MAX if none.
	EMaterialSamplerType GetSamplerType(const MIR::FValue* Uniform) const;

	// Returns the uniform an extern declared for Source during analysis, invalid if none did.
	MIR::FPrimitiveUniformId FindDeclaredPrimitive(const FMaterialUniformSource& Source) const;
	MIR::FTextureUniformId FindDeclaredTexture(const FMaterialUniformSource& Source) const;

	void AddDeclared(const FMaterialUniformSource& Source, MIR::FPrimitiveUniformId Uniform);
	void AddDeclared(const FMaterialUniformSource& Source, MIR::FTextureUniformId Uniform);

	// Returns the source of a uniform of the uniform table of the module.
	const FMaterialUniformSource& GetSource(const MIR::FPrimitiveUniform& Uniform, MIR::FPrimitiveUniformId Id) const;
	const FMaterialUniformSource& GetSource(const MIR::FTextureUniform& Uniform, MIR::FTextureUniformId Id) const;

	// Returns the index of the row a texture uniform has in the uniform table of the material among the ones of its
	// kind, INDEX_NONE if it has none.
	int32 GetTextureRow(MIR::FTextureUniformId Uniform) const;
	void SetTextureRow(MIR::FTextureUniformId Uniform, int32 Row);

private:
	TMap<FMaterialUniformSource, MIR::FValue*> Uniforms;
	TMap<const MIR::FValue*, FMaterialUniformSource> Sources;
	TMap<const MIR::FValue*, EMaterialSamplerType> SamplerTypes;

	// The index of a declared uniform among the primitive or the texture uniforms, depending on the type of its source.
	TMap<FMaterialUniformSource, int32> DeclaredUniforms;
	TMap<int32, FMaterialUniformSource> DeclaredPrimitiveSources;
	TMap<int32, FMaterialUniformSource> DeclaredTextureSources;

	TArray<int32> TextureRows;
};

// A group of uniforms laid out together: what each uniform reads, the MIR uniform table they are declared on, the material
// uniform table they register into, the texture index space their textures are bound through, and how reads of them are printed.
// The base implementation prints reads of the material uniform buffer.
class FMaterialUniformTableData
{
public:
	// InUniformTable is the table the uniforms register into. It must outlive the table data.
	FMaterialUniformTableData(FMaterialModuleData& InModuleData, FMaterialUniformTable& InUniformTable);

	// The uniforms register into a table the table data owns.
	// Exported, with the destructor, only for Engine's uniform table data tests, which build table data on their own.
	UE_API explicit FMaterialUniformTableData(FMaterialModuleData& InModuleData);

	UE_API virtual ~FMaterialUniformTableData();
	UE_NONCOPYABLE(FMaterialUniformTableData);

	// The index of the table data in its module data, see FMaterialModuleData::GetAllUniformTableData(). INDEX_NONE until
	// the module data holds it.
	int32 GetIndex() const { return Index; }
	bool IsRoot() const { return Index == 0; }

	// The MIR uniform table the uniforms are declared on.
	MIR::FUniformTableId GetTable() const { return Sources.Table; }

	// What provides the value of each uniform declared on the table, and the rows its texture uniforms got in it.
	// Sources.Table is the MIR uniform table, whose uniform ids name it.
	FMaterialUniformSources Sources;

	FMaterialUniformTable& GetUniformTable() { return UniformTable; }
	FMaterialUniformTable const& GetUniformTable() const { return UniformTable; }

	// The texture index space of a table data that owns it. Unset for a material translation, whose indices point into the
	// referenced textures of the material.
	TOptional<FMaterialReferencedTextures> OwnedReferencedTextures;

	// Returns the index of a texture in the texture index space, INDEX_NONE if it is not in it.
	UE_API int32 FindTextureIndex(UObject* InTexture) const;

	// Returns the index of a texture collection in the texture index space, INDEX_NONE if it is not in it.
	int32 FindTextureCollectionIndex(UTextureCollection* InTextureCollection) const;

	// Returns the index a texture uniform binds its texture with. Same as FindTextureIndex, except that with
	// OwnedReferencedTextures set a texture it does not hold yet is appended. Called when the uniforms are registered.
	UE_API int32 ResolveTextureIndex(UObject* InTexture);

	// Returns the index a texture collection uniform binds its collection with, see ResolveTextureIndex.
	int32 ResolveTextureCollectionIndex(UTextureCollection* InTextureCollection);

	// Appends the float4 slot InSlotIndex of a region, without swizzle. Root: "__Material_UB__.PreshaderBuffer[3]",
	// "__Material_UB_VS__.PreshaderBuffer[3]" in the vertex stage, same prefixes for the methods below.
	virtual void AppendPreshaderSlotHLSL(FString& OutHLSL, MIR::EStage InStage, EMaterialPreshaderRegion InRegion, uint32 InSlotIndex) const;

	// Appends the texture bound at InUniformIndex among the ones of its type. Root: "__Material_UB__.Texture2D_0".
	virtual void AppendTextureHLSL(FString& OutHLSL, MIR::EStage InStage, FStringView InTypeName, int32 InUniformIndex) const;

	// Appends the sampler that goes with that texture. Root: "__Material_UB__.Texture2D_0Sampler".
	virtual void AppendTextureSamplerHLSL(FString& OutHLSL, MIR::EStage InStage, FStringView InTypeName, int32 InUniformIndex) const;

	// Appends the texture collection bound at InUniformIndex. Root: "__Material_UB__.TextureCollection_0".
	virtual void AppendTextureCollectionHLSL(FString& OutHLSL, MIR::EStage InStage, int32 InUniformIndex) const;

	// Appends a VT or virtual collection member.
	virtual void AppendResourceHLSL(FString& OutHLSL, MIR::EStage InStage, EMaterialTableResource InResource, int32 InIndex) const;

	// Returns the virtual path of the shader file declaring what the reads of the table print as, null when the material
	// template declares it, as it does for the root.
	virtual TCHAR const* GetShaderIncludePath() const { return nullptr; }

	// Returns the read of a resource AppendResourceHLSL prints, to stream into an extern printer, which gives the stage.
	UE_API FMaterialTableResourceRead Resource(const EMaterialTableResource InResource, const int32 InIndex) const;

	// The number of virtual texture feedback requests the code reading the table makes. Set by the virtual texture post analysis.
	int32 NumVirtualTextureFeedbackRequests = 0;

private:
	friend struct FMaterialModuleData;

	int32 Index = INDEX_NONE;
	FMaterialModuleData& ModuleData;

	// Set when the table data owns the table, declared before UniformTable so that it is constructed first.
	TUniquePtr<FMaterialUniformTable> OwnedUniformTable;
	FMaterialUniformTable& UniformTable;
};

// A resource of a uniform table, see FMaterialUniformTableData::Resource(). It refers to the table data, so it is
// streamed in the statement that makes it.
struct FMaterialTableResourceRead
{
	FMaterialUniformTableData const& TableData;
	EMaterialTableResource Resource;
	int32 Index;
};

// Prints the resource InRead reads, the way its table data spells it in the stage of the printer.
UE_API MIR::FExternPrinterHLSL& operator<<(MIR::FExternPrinterHLSL& Printer, FMaterialTableResourceRead const& InRead);

namespace MaterialTranslation
{

// Returns the HLSL name of the material uniform buffer in the given shader stage, for externs reading uniforms.
inline const TCHAR* GetMaterialUBName(MIR::EStage Stage)
{
	return Stage == MIR::Stage_Vertex ? TEXT("__Material_UB_VS__") : TEXT("__Material_UB__");
}

// The table data of the extern being analyzed or printed: the one of the uniform table of the entry point analyzing or
// printing it, which it declares its uniforms in and whose resources it prints.
UE_API FMaterialUniformTableData& GetMaterialUniformTableData(MIR::FExternAnalysisContext& InContext);
UE_API FMaterialUniformTableData const& GetMaterialUniformTableData(MIR::FExternPrinterHLSL const& InPrinter);

// Returns the uniform holding what the renderer packs for a source, which the extern being analyzed reads. The first
// extern reading it declares it.
UE_API MIR::FPrimitiveUniformId ReadPackedUniform(MIR::FExternAnalysisContext& Context, EMaterialUniformSourceKind Kind, const MIR::FValue* Owner, int32 Id = 0, int32 Element = 0);

// Returns the uniform an extern declared for what the renderer packs for a source, in the table data of the extern InPrinter prints.
UE_API MIR::FPrimitiveUniformId GetPackedUniform(MIR::FExternPrinterHLSL const& InPrinter, EMaterialUniformSourceKind Kind, const MIR::FValue* Owner, int32 Id = 0, int32 Element = 0);

// Returns the uniform of the textures of the stack with the given id, which the extern being analyzed reads. The first
// extern reading it declares it.
UE_API MIR::FTextureUniformId ReadTextureUniform(MIR::FExternAnalysisContext& Context, MIR::FType Type, EMaterialUniformSourceKind Kind, int32 Id);

// Returns the index of the row the uniform table of the extern InPrinter prints has for the textures of the stack with the given id.
UE_API int32 GetTextureRow(MIR::FExternPrinterHLSL const& InPrinter, MIR::FType Type, EMaterialUniformSourceKind Kind, int32 Id);

// Returns the index of the row the uniform table of a texture uniform value has for its texture.
UE_API int32 GetTextureRow(const MIR::FModule& Module, const MIR::FValue* TextureUniform);

// Returns the index of the texture a texture value binds among the textures the material references, INDEX_NONE when it has none.
UE_API int32 GetTextureReferenceIndex(const MIR::FModule& Module, const MIR::FValue* Value);

// Records where the uniforms of each uniform table of an analyzed module are in its buffer and what provides the value
// of each in its material uniform table, along with its preshader.
// The root table data fills the uniform table of the compilation output.
// Uniforms the material has no value for are module errors.
void RegisterMaterialUniforms(MIR::FModule& Module, const MIR::FModuleAnalysisResult& Analysis, FMaterialFrontend& Frontend);

// Records the parameter collections the module reads in the uniform table of its compilation output.
void RegisterMaterialParameterCollections(MIR::FModule& Module);

} // namespace MaterialTranslation

#undef UE_API

#endif // WITH_EDITOR
