// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The texture kinds the material emitter translates through an interface instead of knowing them: virtual textures
// (streamed, runtime and mesh paint), virtual texture collections and material cache fields. They are all MIR user
// types, so the emitter checks IsUserType() before asking, and ordinary textures never reach the interface.

#pragma once

#if WITH_EDITOR

#include "Engine/TextureDefines.h"
#include "MaterialValueType.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "MIR/MIREmitter.h"
#include "VirtualTexturingFwd.h"
#include "VT/RuntimeVirtualTextureEnum.h"

#define UE_API MATERIALBUILD_API

class FMaterial;
class URuntimeVirtualTexture;
class UObject;
class UTexture;
class UTextureCollection;
enum EMaterialSamplerType : int;
struct FMaterialParameterInfo;
struct FShaderCompilerEnvironment;

namespace MaterialTranslation
{

struct FRuntimeVirtualTextureSampleParams
{
	// Name of the texture parameter, or None for a texture that isn't a parameter.
	FName Name;

	// The texture sampled, with the content and page table packing it was made with.
	URuntimeVirtualTexture* Texture = nullptr;
	ERuntimeVirtualTextureMaterialType MaterialType = ERuntimeVirtualTextureMaterialType::BaseColor;
	bool bSinglePhysicalSpace = true;

	// The UV sampled at, or the absolute world position (double3) when bWorldPosition is set.
	MIR::FValueRef Coordinates;
	bool bWorldPosition = false;

	FMaterialEmitter::FTextureSampleMip Mip;

	// Whether the derivatives of Mip are those of the world position rather than of the UV.
	bool bWorldDerivatives = false;

	ESamplerSourceMode SamplerSourceMode = SSM_Clamp_WorldGroupSettings;
	bool bEnableFeedback = true;
};

inline constexpr int32 NumRuntimeVirtualTextureSampleValues = 8;

class ITextureKindTranslator
{
public:
	virtual ~ITextureKindTranslator() = default;

	// The MIR type of MCT_TextureVirtual, MCT_TextureMeshPaint or MCT_MaterialCacheField.
	virtual MIR::FType GetType(EMaterialValueType Type) const = 0;

	// The material value type of a user type, MCT_Unknown if it isn't one of these kinds.
	virtual EMaterialValueType GetMaterialValueType(MIR::FType Type) const = 0;

	// The material value type of a texture object that isn't a UTexture (a runtime virtual texture), MCT_Unknown for others.
	virtual EMaterialValueType GetMaterialValueType(const UObject* TextureObject) const = 0;

	// Whether a user type is a virtual texture, or a virtual texture collection.
	virtual bool IsTexture(MIR::FType Type) const = 0;
	virtual bool IsCollection(MIR::FType Type) const = 0;

	// Whether Value is a texture read from a virtual texture collection. It has no texture object or size.
	virtual bool IsTextureFromCollection(MIR::FValueRef Value) const = 0;

	// The texture uniform under the virtual texture Value; the second keeps the side effects Value carries.
	virtual MIR::FValueRef GetUniformValue(MIR::FValueRef Value) const = 0;
	virtual MIR::FValueRef EmitUniformValue(FMaterialEmitter& Em, MIR::FValueRef Value) const = 0;

	// The index of the texture reference of the virtual texture Value, from the analysis of Module.
	virtual int32 GetReferenceIndex(const MIR::FModule& Module, const MIR::FValue* Value) const = 0;

	// The virtual texture uniform of Texture, a texture of MCT_TextureVirtual.
	virtual MIR::FValueRef EmitTextureUniform(FMaterialEmitter& Em, FName Name, UTexture* Texture, EMaterialSamplerType SamplerType) const = 0;

	// The uniform of a virtual texture collection.
	virtual MIR::FValueRef EmitCollectionUniform(FMaterialEmitter& Em, FName Name, UTextureCollection* TextureCollection) const = 0;

	// The mesh paint virtual texture of the shaded primitive.
	virtual MIR::FValueRef EmitMeshPaintTexture(FMaterialEmitter& Em) const = 0;

	// A sample of a runtime virtual texture: the aggregate of its NumRuntimeVirtualTextureSampleValues values.
	virtual MIR::FValueRef EmitRuntimeVirtualTextureSample(FMaterialEmitter& Em, const FRuntimeVirtualTextureSampleParams& Params) const = 0;

	// A read of the attribute set AttributeSet of the sparse volume texture Texture at the 3D coordinates UVW.
	virtual MIR::FValueRef EmitSparseVolumeTextureSample(FMaterialEmitter& Em, MIR::FValueRef Texture, MIR::FValueRef UVW, const FMaterialEmitter::FTextureSampleMip& Mip, int32 AttributeSet, ESamplerSourceMode SamplerSourceMode) const = 0;

	// The material cache field parameter ParameterName.
	virtual MIR::FValueRef EmitMaterialCacheFieldParameter(FMaterialEmitter& Em, FName ParameterName) const = 0;

	// Reads of a virtual texture, as the FMaterialEmitter texture reads of the same names.
	virtual MIR::FValueRef EmitGather(FMaterialEmitter& Em, MIR::FValueRef Texture, MIR::FValueRef TexCoord, MIR::ETextureReadMode GatherMode, const MIR::FTextureSampleAttributes& Attributes, bool bEnableFeedback) const = 0;
	virtual MIR::FValueRef EmitSample(FMaterialEmitter& Em, MIR::FValueRef Texture, MIR::FValueRef TexCoord, bool bAutomaticViewMipBias, const MIR::FTextureSampleAttributes& Attributes, bool bEnableFeedback) const = 0;
	virtual MIR::FValueRef EmitSampleLevel(FMaterialEmitter& Em, MIR::FValueRef Texture, MIR::FValueRef TexCoord, MIR::FValueRef MipLevel, bool bAutomaticViewMipBias, const MIR::FTextureSampleAttributes& Attributes, bool bEnableFeedback) const = 0;
	virtual MIR::FValueRef EmitSampleBias(FMaterialEmitter& Em, MIR::FValueRef Texture, MIR::FValueRef TexCoord, MIR::FValueRef MipBias, bool bAutomaticViewMipBias, const MIR::FTextureSampleAttributes& Attributes, bool bEnableFeedback) const = 0;
	virtual MIR::FValueRef EmitSampleGrad(FMaterialEmitter& Em, MIR::FValueRef Texture, MIR::FValueRef TexCoord, MIR::FValueRef TexCoordDdx, MIR::FValueRef TexCoordDdy, bool bAutomaticViewMipBias, const MIR::FTextureSampleAttributes& Attributes, bool bEnableFeedback) const = 0;

	// The virtual texture Value as custom HLSL takes a texture and its sampler.
	virtual MIR::FValueRef EmitCustomHLSLInput(FMaterialEmitter& Em, MIR::FValueRef Value) const = 0;

	// The texture at Index of the virtual texture collection Collection, and the number of textures in it.
	virtual MIR::FValueRef EmitTextureFromCollection(FMaterialEmitter& Em, MIR::FValueRef Collection, MIR::FValueRef Index, MIR::FType MemberType) const = 0;
	virtual MIR::FValueRef EmitCollectionCount(FMaterialEmitter& Em, MIR::FValueRef Collection) const = 0;

	// Whether Module samples or writes a material cache.
	virtual bool UsesMaterialCache(const MIR::FModule& Module) const = 0;

	// Emits the material cache outputs and errors the expressions of Module deferred. Called at root scope once the
	// expression graph is built.
	virtual void PostBuild(FMaterialEmitter& Em, MIR::FModule& Module) const = 0;

	// Records the virtual texture feedback and lookup counts of Module once it is analyzed.
	virtual void PostAnalyze(MIR::FModule& Module) const = 0;

	// What the virtual texture stack StackIndex of the analyzed Module reads: the uniform value of the virtual texture of
	// each layer, null for a layer no texture is set to, and the index of the referenced texture the stack is preallocated
	// for, INDEX_NONE if none.
	virtual void GetStackLayout(const MIR::FModule& Module, int32 StackIndex, TArray<const MIR::FValue*, TInlineAllocator<VIRTUALTEXTURE_SPACE_MAXLAYERS>>& OutLayers, int32& OutPreallocatedStackTextureIndex) const = 0;

	// The tag of each material cache tag stack of Module, and the parameter of each of its field stacks.
	virtual void GetMaterialCacheStacks(const MIR::FModule& Module, TArray<FGuid>& OutTags, TArray<FMaterialParameterInfo>& OutFieldParameters) const = 0;

	// Adds the material cache template parameters of Material's shader code, and the virtual texture and material cache
	// shader defines.
	virtual void GenerateHLSL(const FMaterial* Material, const MIR::FModule* Module, TMap<FString, FString>& OutParameters) const = 0;
	virtual void ModifyCompilationEnvironment(const FMaterial* Material, const MIR::FModule* Module, FShaderCompilerEnvironment& OutEnvironment) const = 0;
};

// Returns the installed texture kind translator, or the default one, which knows no texture kinds.
UE_API const ITextureKindTranslator& GetTextureKindTranslator();

// Installs Translator; null puts back the default. Engine installs its translator during its static initialization,
// before any material translates; reads don't synchronize with installs.
UE_API void SetTextureKindTranslator(const ITextureKindTranslator* Translator);

// Converts a TextureAddress enum to its corresponding virtual texture HLSL address mode string.
UE_API const TCHAR* GetVTAddressMode(TextureAddress Address);

// Whether Type is a virtual texture, or a virtual texture collection. Those are user types, so other types don't call
// the texture kind translator.
inline bool IsTextureKindTexture(MIR::FType Type)
{
	return Type.IsUserType() && GetTextureKindTranslator().IsTexture(Type);
}

inline bool IsTextureKindCollection(MIR::FType Type)
{
	return Type.IsUserType() && GetTextureKindTranslator().IsCollection(Type);
}

} // namespace MaterialTranslation

#undef UE_API

#endif // WITH_EDITOR
