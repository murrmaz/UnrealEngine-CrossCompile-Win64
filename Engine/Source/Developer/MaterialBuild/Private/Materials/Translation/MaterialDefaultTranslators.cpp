// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The Substrate and texture kind translators the material translator uses when no module installed its own, as in a
// process without Engine. Materials then translate without Substrate and without virtual textures or material caches.

#if WITH_EDITOR

#include "Materials/Translation/MaterialTextureKindTranslation.h"
#include "Materials/Translation/MaterialTranslator_MIR.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialSubstrateTranslation.h"

namespace MaterialTranslation
{

class FDefaultSubstrateTranslator final : public ISubstrateTranslator
{
public:
	virtual MIR::FType GetDataType() const override { return MIR::FType::MakePoison(); }
	virtual bool IsData(const MIR::FType&) const override { return false; }
	virtual MIR::FValueRef EmitDefaultSlab(MIR::FEmitter& Em) const override { return Em.Error(GSubstrateUnavailable); }
	virtual void Initialize(FMaterialEmitter&, const FMaterialModuleParams&) const override {}
	virtual void GetFrontMaterialInputs(FMaterialEmitter&, TArray<const FExpressionInput*>&) const override {}
	virtual MIR::FValueRef EmitFrontMaterial(FMaterialEmitter&, MIR::FValueRef) const override { return {}; }
	// Only called on a value of the Substrate data type, which only an installed translator makes, so it is never called.
	virtual MIR::FValueRef EmitPreviewColor(FMaterialEmitter& Em) const override { return Em.Error(GSubstrateUnavailable); }
	virtual void GenerateOutputAndDefines(MIR::FModule&, MIR::FUserData&, const FMaterialModuleParams&) const override {}
	virtual void UpdateAnisotropy(MIR::FUserData&, bool) const override {}
	// The override is recorded in a Substrate translator's own build data, and the default keeps none.
	virtual void SetShadingModelOverriddenToDefaultLit(FMaterialEmitter&) const override {}

private:
	static constexpr FStringView GSubstrateUnavailable = TEXTVIEW("Substrate is not available: no Substrate translator is installed.");
};

class FDefaultTextureKindTranslator final : public ITextureKindTranslator
{
public:
	virtual MIR::FType GetType(EMaterialValueType) const override { return MIR::FType::MakePoison(); }
	virtual EMaterialValueType GetMaterialValueType(MIR::FType) const override { return MCT_Unknown; }
	virtual EMaterialValueType GetMaterialValueType(const UObject*) const override { return MCT_Unknown; }
	virtual bool IsTexture(MIR::FType) const override { return false; }
	virtual bool IsCollection(MIR::FType) const override { return false; }
	virtual bool IsTextureFromCollection(MIR::FValueRef) const override { return false; }

	// A virtual texture, a virtual texture collection, the mesh paint texture or a material cache field needs Engine.
	virtual MIR::FValueRef EmitTextureUniform(FMaterialEmitter& Em, FName, UTexture*, EMaterialSamplerType) const override { return Em.Error(GUnavailable); }
	virtual MIR::FValueRef EmitCollectionUniform(FMaterialEmitter& Em, FName, UTextureCollection*) const override { return Em.Error(GUnavailable); }
	virtual MIR::FValueRef EmitMeshPaintTexture(FMaterialEmitter& Em) const override { return Em.Error(GUnavailable); }
	virtual MIR::FValueRef EmitRuntimeVirtualTextureSample(FMaterialEmitter& Em, const FRuntimeVirtualTextureSampleParams&) const override { return Em.Error(GUnavailableRuntimeVirtualTextureSample); }
	virtual MIR::FValueRef EmitSparseVolumeTextureSample(FMaterialEmitter& Em, MIR::FValueRef, MIR::FValueRef, const FMaterialEmitter::FTextureSampleMip&, int32, ESamplerSourceMode) const override { return Em.Error(GUnavailableSparseVolumeTextureSample); }
	virtual MIR::FValueRef EmitMaterialCacheFieldParameter(FMaterialEmitter& Em, FName) const override { return Em.Error(GUnavailable); }

	// These take values or virtual texture sources of the texture kinds, which only an installed translator makes, so they
	// are never called.
	virtual MIR::FValueRef GetUniformValue(MIR::FValueRef Value) const override { return Value; }
	virtual MIR::FValueRef EmitUniformValue(FMaterialEmitter&, MIR::FValueRef Value) const override { return Value; }
	virtual int32 GetReferenceIndex(const MIR::FModule&, const MIR::FValue*) const override { return INDEX_NONE; }
	virtual MIR::FValueRef EmitGather(FMaterialEmitter& Em, MIR::FValueRef, MIR::FValueRef, MIR::ETextureReadMode, const MIR::FTextureSampleAttributes&, bool) const override { return Em.Error(GUnavailable); }
	virtual MIR::FValueRef EmitSample(FMaterialEmitter& Em, MIR::FValueRef, MIR::FValueRef, bool, const MIR::FTextureSampleAttributes&, bool) const override { return Em.Error(GUnavailable); }
	virtual MIR::FValueRef EmitSampleLevel(FMaterialEmitter& Em, MIR::FValueRef, MIR::FValueRef, MIR::FValueRef, bool, const MIR::FTextureSampleAttributes&, bool) const override { return Em.Error(GUnavailable); }
	virtual MIR::FValueRef EmitSampleBias(FMaterialEmitter& Em, MIR::FValueRef, MIR::FValueRef, MIR::FValueRef, bool, const MIR::FTextureSampleAttributes&, bool) const override { return Em.Error(GUnavailable); }
	virtual MIR::FValueRef EmitSampleGrad(FMaterialEmitter& Em, MIR::FValueRef, MIR::FValueRef, MIR::FValueRef, MIR::FValueRef, bool, const MIR::FTextureSampleAttributes&, bool) const override { return Em.Error(GUnavailable); }
	virtual MIR::FValueRef EmitCustomHLSLInput(FMaterialEmitter& Em, MIR::FValueRef) const override { return Em.Error(GUnavailable); }
	virtual MIR::FValueRef EmitTextureFromCollection(FMaterialEmitter& Em, MIR::FValueRef, MIR::FValueRef, MIR::FType) const override { return Em.Error(GUnavailable); }
	virtual MIR::FValueRef EmitCollectionCount(FMaterialEmitter& Em, MIR::FValueRef) const override { return Em.Error(GUnavailable); }
	virtual void GetStackLayout(const MIR::FModule&, int32, TArray<const MIR::FValue*, TInlineAllocator<VIRTUALTEXTURE_SPACE_MAXLAYERS>>& OutLayers, int32& OutPreallocatedStackTextureIndex) const override
	{
		OutLayers.Reset();
		OutPreallocatedStackTextureIndex = INDEX_NONE;
	}

	virtual bool UsesMaterialCache(const MIR::FModule&) const override { return false; }
	virtual void PostBuild(FMaterialEmitter&, MIR::FModule&) const override {}
	virtual void PostAnalyze(MIR::FModule&) const override {}
	virtual void GetMaterialCacheStacks(const MIR::FModule&, TArray<FGuid>&, TArray<FMaterialParameterInfo>&) const override {}
	virtual void GenerateHLSL(const FMaterial*, const MIR::FModule*, TMap<FString, FString>&) const override {}
	virtual void ModifyCompilationEnvironment(const FMaterial*, const MIR::FModule*, FShaderCompilerEnvironment&) const override {}

private:
	static constexpr FStringView GUnavailable = TEXTVIEW("Virtual textures and material caches are not available: no texture kind translator is installed.");
	static constexpr FStringView GUnavailableRuntimeVirtualTextureSample = TEXTVIEW("Runtime virtual texture samples are not available: no texture kind translator is installed.");
	static constexpr FStringView GUnavailableSparseVolumeTextureSample = TEXTVIEW("Sparse volume texture samples are not available: no texture kind translator is installed.");
};

// The installed pointers are constant-initialized to null, so a translator installed during another module's static
// initialization is kept whatever order the modules initialize in. Null means the default translator.
static const FDefaultSubstrateTranslator GDefaultSubstrateTranslator;
static const FDefaultTextureKindTranslator GDefaultTextureKindTranslator;
static const ISubstrateTranslator* GSubstrateTranslator = nullptr;
static const ITextureKindTranslator* GTextureKindTranslator = nullptr;

const ISubstrateTranslator& GetSubstrateTranslator()
{
	return GSubstrateTranslator ? *GSubstrateTranslator : GDefaultSubstrateTranslator;
}

void SetSubstrateTranslator(const ISubstrateTranslator* Translator)
{
	GSubstrateTranslator = Translator;
}

const ITextureKindTranslator& GetTextureKindTranslator()
{
	return GTextureKindTranslator ? *GTextureKindTranslator : GDefaultTextureKindTranslator;
}

void SetTextureKindTranslator(const ITextureKindTranslator* Translator)
{
	GTextureKindTranslator = Translator;
}

const TCHAR* GetVTAddressMode(TextureAddress Address)
{
	switch (Address)
	{
		case TA_Wrap: return TEXT("VTADDRESSMODE_WRAP");
		case TA_Clamp: return TEXT("VTADDRESSMODE_CLAMP");
		case TA_Mirror: return TEXT("VTADDRESSMODE_MIRROR");
		default: checkNoEntry(); return nullptr;
	}
}

bool Private::IsUsingDefaultTranslators()
{
	return GSubstrateTranslator == nullptr || GTextureKindTranslator == nullptr;
}

} // namespace MaterialTranslation

#endif // WITH_EDITOR
