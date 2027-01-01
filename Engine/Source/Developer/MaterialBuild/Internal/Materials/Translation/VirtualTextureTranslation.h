// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
#pragma once

#if WITH_EDITOR

#include "MaterialValueType.h"
#include "MIR/MIREmitter.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialTextureKindTranslation.h"
#include "VT/RuntimeVirtualTextureEnum.h"

#define UE_API MATERIALBUILD_API

class FMaterial;
struct FShaderCompilerEnvironment;
class URuntimeVirtualTexture;
class UTexture;
class UTextureCollection;
enum class EMaterialCacheAttribute : uint8;
struct FMaterialCacheAttributeDecl;
struct FMaterialCacheTagLayout;

namespace MaterialTranslation
{

struct FMaterialCacheSampleParams
{
	// The cache's tag layout, and the tag attributes to read.
	const FMaterialCacheTagLayout* TagLayout = nullptr;
	TConstArrayView<FMaterialCacheAttributeDecl> Attributes;

	// Where the cache is: Source, a field or a tag offset (int); otherwise the cache of primitive ID Primitive (int), or
	// of the shaded primitive when both are null.
	MIR::FValueRef Source;
	MIR::FValueRef Primitive;

	// Whether the field is the one of the scene's global field grid covering the position, ignoring Source.
	bool bGlobalField = false;

	// The UV sampled at, or when bPosition is set, the absolute world position the field maps to a UV. Null for the
	// first texture coordinate, or the world position of the pixel.
	MIR::FValueRef Coordinates;
	bool bPosition = false;

	// Whether a position sample computes the address in the field in the shader rather than with the texture unit.
	bool bAnalyticField = false;

	// The surface distance where the field has no data.
	float SurfaceDistanceFallback = 1024.0f;

	// The derivatives of Mip are those of the UV.
	FMaterialEmitter::FTextureSampleMip Mip;

	// Whether to also read the geometric normal stored next to a world space normal.
	bool bGeometricNormal = false;
};

// The sources of a material cache sample other than a field and the shaded primitive.
enum class EMaterialCacheSource : uint8
{
	Primitive,

	TagOffset,

	// The global field grid's field covering the sampled position.
	GlobalField,
};

UE_API MIR::FType GetVirtualTextureType();

UE_API MIR::FType GetRuntimeVirtualTextureType(bool bAdaptive);

UE_API MIR::FType GetMeshPaintVirtualTextureType();

UE_API bool IsVirtualTextureType(MIR::FType Type);

UE_API bool IsVirtualTextureCollectionType(MIR::FType Type);

UE_API bool IsTextureFromVirtualCollection(MIR::FValueRef Value);

UE_API bool IsMeshPaintVirtualTextureType(MIR::FType Type);

UE_API EMaterialValueType GetVirtualTextureMaterialValueType(MIR::FType Type);

UE_API EMaterialValueType GetVirtualTextureMaterialValueType(const UObject* TextureObject);

// Adapts a virtual texture source to the texture and sampler ABI used by custom HLSL.
[[nodiscard]] UE_API MIR::FValueRef EmitVirtualTextureCustomHLSLInput(FMaterialEmitter& Em, MIR::FValueRef Value);

// Returns the uniform texture reference assigned during analysis.
UE_API int32 GetVirtualTextureReferenceIndex(const MIR::FModule& Module, const MIR::FValue* Value);

// Unwraps a virtual texture source to its underlying texture uniform.
[[nodiscard]] UE_API MIR::FValueRef GetVirtualTextureUniformValue(MIR::FValueRef Value);

// As above, preserving side effects.
[[nodiscard]] UE_API MIR::FValueRef GetVirtualTextureUniformValue(FMaterialEmitter& Em, MIR::FValueRef Value);

// Emits a texture uniform, using a virtual texture source when required.
[[nodiscard]] UE_API MIR::FValueRef EmitVirtualTextureUniform(FMaterialEmitter& Em, FName Name, UTexture* Texture, EMaterialSamplerType SamplerType);

// Emits a runtime virtual texture source, optionally at preallocated stack indices.
[[nodiscard]] UE_API MIR::FValueRef EmitRuntimeVirtualTextureUniform(FMaterialEmitter& Em, FName Name, URuntimeVirtualTexture* VirtualTexture, EMaterialSamplerType SamplerType, int32 VTLayerIndex = INDEX_NONE, int32 VTPageTableIndex = 0);

[[nodiscard]] UE_API MIR::FValueRef EmitMeshPaintVirtualTexture(FMaterialEmitter& Em);

[[nodiscard]] UE_API MIR::FValueRef EmitVirtualTextureCollection(FMaterialEmitter& Em, FName Name, UTextureCollection* TextureCollection);

[[nodiscard]] UE_API MIR::FValueRef EmitTextureFromVirtualCollection(FMaterialEmitter& Em, MIR::FValueRef Collection, MIR::FValueRef Index, MIR::FType MemberType);

[[nodiscard]] UE_API MIR::FValueRef EmitVirtualTextureCollectionCount(FMaterialEmitter& Em, MIR::FValueRef Collection);

[[nodiscard]] UE_API MIR::FValueRef EmitVirtualTextureGather(FMaterialEmitter& Em, MIR::FValueRef Texture, MIR::FValueRef TexCoord, MIR::ETextureReadMode GatherMode, const MIR::FTextureSampleAttributes& Attributes, bool bEnableFeedback = true);

[[nodiscard]] UE_API MIR::FValueRef EmitVirtualTextureSample(FMaterialEmitter& Em, MIR::FValueRef Texture, MIR::FValueRef TexCoord, bool bAutomaticViewMipBias, const MIR::FTextureSampleAttributes& Attributes, bool bEnableFeedback = true);

[[nodiscard]] UE_API MIR::FValueRef EmitVirtualTextureSampleLevel(FMaterialEmitter& Em, MIR::FValueRef Texture, MIR::FValueRef TexCoord, MIR::FValueRef MipLevel, bool bAutomaticViewMipBias, const MIR::FTextureSampleAttributes& Attributes, bool bEnableFeedback = true);

[[nodiscard]] UE_API MIR::FValueRef EmitVirtualTextureSampleBias(FMaterialEmitter& Em, MIR::FValueRef Texture, MIR::FValueRef TexCoord, MIR::FValueRef MipBias, bool bAutomaticViewMipBias, const MIR::FTextureSampleAttributes& Attributes, bool bEnableFeedback = true);

[[nodiscard]] UE_API MIR::FValueRef EmitVirtualTextureSampleGrad(FMaterialEmitter& Em, MIR::FValueRef Texture, MIR::FValueRef TexCoord, MIR::FValueRef TexCoordDdx, MIR::FValueRef TexCoordDdy, bool bAutomaticViewMipBias, const MIR::FTextureSampleAttributes& Attributes, bool bEnableFeedback = true);

enum class EMaterialCacheAttributeDecode : uint8
{
	None,
	WorldSpaceNormal,
	WorldSpaceGeometricNormal,
	TangentSpaceNormal,
	BaseColorYCoCg,
};

struct FMaterialCacheAttributeDecode
{
	int32 LayerIndex = INDEX_NONE;
	int32 SwizzleOffset = 0;
	int32 StoredComponentCount = 0;
	EMaterialCacheAttributeDecode Op = EMaterialCacheAttributeDecode::None;
};

UE_API MIR::FType GetMaterialCacheFieldType();

UE_API bool IsMaterialCacheFieldType(MIR::FType Type);

// Why a tag of Layout can't be written or sampled (no layers, or missing those surface distance is reconstructed from),
// empty if it can. Same checks as the legacy translator.
UE_API FString GetMaterialCacheTagLayoutError(const FMaterialCacheTagLayout& Layout);

// Returns the stack index, reusing the stack of an identical layout.
UE_API int32 RegisterMaterialCacheTagStack(FMaterialEmitter& Em, const FMaterialCacheTagLayout& Layout);

/** Returns the field stack index, reusing the stack of the same parameter */
UE_API int32 RegisterMaterialCacheFieldStack(FMaterialEmitter& Em, FName ParameterName);

[[nodiscard]] UE_API MIR::FValueRef EmitMaterialCacheFieldParameter(FMaterialEmitter& Em, FName ParameterName);

// The struct of the values a runtime virtual texture sample holds.
UE_API const MIR::FAggregate* GetRuntimeVirtualTextureSampleAggregate();

// Samples a runtime virtual texture, returning an FRuntimeVirtualTextureSample of BaseColor, Specular, Roughness, Normal,
// WorldHeight, Mask, Displacement and Mask4. Values the texture doesn't hold are defaults, and so is every value when
// the texture is null or the platform lacks virtual texturing.
UE_API MIR::FValueRef EmitRuntimeVirtualTextureSample(FMaterialEmitter& Em, const FRuntimeVirtualTextureSampleParams& Params);

// The structs of the source and of the options of a Material Cache sample.
UE_API const MIR::FAggregate* GetMaterialCacheSourceAggregate();
UE_API const MIR::FAggregate* GetMaterialCacheOptionsAggregate();

// A material cache source of Kind. Value (int) is the primitive ID or the tag offset.
UE_API MIR::FValueRef EmitMaterialCacheSource(FMaterialEmitter& Em, EMaterialCacheSource Kind, MIR::FValueRef Value = {});
// Sets where and how Params samples. Source is null for the shaded primitive, a field, or a material cache source of
// constant kind. Options, null for the defaults, is a constant FMaterialCacheOptions for position samples. Returns the
// error, null if none.
UE_API MIR::FValueRef SetMaterialCacheSampleSource(FMaterialEmitter& Em, FMaterialCacheSampleParams& Params, MIR::FValueRef Source, MIR::FValueRef Options = {});
// Samples a material cache, returning a struct of the values of the attributes of Params.Attributes in order, then of the
// geometric normal if requested, named like the attributes of the tag. A surface distance, measured from the position
// sampled at, is an error when sampling at a UV, reported if it is read. Returns the error on error.
UE_API MIR::FValueRef EmitMaterialCacheSample(FMaterialEmitter& Em, const FMaterialCacheSampleParams& Params);

UE_API MIR::FType GetMaterialCacheABufferType(FMaterialEmitter& Em, int32 StackIndex);

[[nodiscard]] UE_API MIR::FValueRef EmitMaterialCacheTexture(FMaterialEmitter& Em, int32 StackIndex, int32 LayerIndex);

/** A null TagOffset binds the shaded primitive's own tag */
[[nodiscard]] UE_API MIR::FValueRef EmitMaterialCacheBinding(FMaterialEmitter& Em, MIR::FValueRef Texture, MIR::FValueRef TagOffset);

UE_API FMaterialCacheAttributeDecode GetMaterialCacheAttributeDecode(const FMaterialCacheTagLayout& Layout, int32 PackedAttributeIndex);

// Keeps a writer error live so compatibility compiles still report it, even when no MaterialCache output is emitted.
[[nodiscard]] UE_API MIR::FValueRef RetainMaterialCacheError(FMaterialEmitter& Em, MIR::FValueRef Value);

// Returns a retained error if the stack already has a writer.
[[nodiscard]] UE_API MIR::FValueRef RecordMaterialCacheOutput(FMaterialEmitter& Em, int32 StackIndex, MIR::FValueRef Value, const TCHAR* TagName);

UE_API bool UsesMaterialCache(const MIR::FModule& Module);

// Emits deferred MaterialCache outputs. Called at root scope once the expression graph is built.
UE_API void PostBuildVirtualTextures(FMaterialEmitter& Em, MIR::FModule& Module);

UE_API void PostAnalyzeVirtualTextures(MIR::FModule& Module);

// Gets what the virtual texture stack with the given index reads once the module is analyzed: the uniform value of the
// virtual texture of each layer, null for a layer no texture is set to, and the index of the referenced texture the
// stack is preallocated for, INDEX_NONE if none.
void GetVirtualTextureStackLayout(const MIR::FModule& Module, int32 StackIndex, TArray<const MIR::FValue*, TInlineAllocator<VIRTUALTEXTURE_SPACE_MAXLAYERS>>& OutLayers, int32& OutPreallocatedStackTextureIndex);

// Gets the tag of each material cache tag stack of the module and the parameter of each of its field stacks.
void GetMaterialCacheStacks(const MIR::FModule& Module, TArray<FGuid>& OutTags, TArray<FMaterialParameterInfo>& OutFieldParameters);

UE_API void GenerateVirtualTextureHLSL(const FMaterial* Material, const MIR::FModule* Module, TMap<FString, FString>& OutParameters);

UE_API void ModifyVirtualTextureCompilationEnvironment(const FMaterial* Material, const MIR::FModule* Module, FShaderCompilerEnvironment& OutEnvironment);

} // namespace MaterialTranslation

#undef UE_API

#endif // WITH_EDITOR
