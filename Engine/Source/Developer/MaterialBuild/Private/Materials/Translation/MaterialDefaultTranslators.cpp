// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The Substrate translator the material translator uses when no module installed its own, as in a process without Engine.
// Materials then translate without Substrate.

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

// The installed pointer is constant-initialized to null, so a translator installed during another module's static
// initialization is kept whatever order the modules initialize in. Null means the default translator.
static const FDefaultSubstrateTranslator GDefaultSubstrateTranslator;
static const ISubstrateTranslator* GSubstrateTranslator = nullptr;

const ISubstrateTranslator& GetSubstrateTranslator()
{
	return GSubstrateTranslator ? *GSubstrateTranslator : GDefaultSubstrateTranslator;
}

void SetSubstrateTranslator(const ISubstrateTranslator* Translator)
{
	GSubstrateTranslator = Translator;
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

bool Private::IsUsingDefaultSubstrateTranslator()
{
	return GSubstrateTranslator == nullptr;
}

} // namespace MaterialTranslation

#endif // WITH_EDITOR
