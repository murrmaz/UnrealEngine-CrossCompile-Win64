// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_LOW_LEVEL_TESTS && WITH_EDITOR

#include "Containers/StringConv.h"
#include "MaterialKeyGeneratorContext.h"
#include "MaterialShared.h"
#include "Materials/MaterialAttributeDefinitions.h"
#include "Materials/MaterialShaderMapKey.h"
#include "Math/UnrealMathUtility.h"
#include "Misc/App.h"
#include "Misc/StringBuilder.h"
#include "RHIStrings.h"
#include "Serialization/CompactBinary.h"
#include "Serialization/CompactBinaryWriter.h"
#include "Serialization/ShaderKeyGenerator.h"
#include "Shader.h"
#include "ShaderCore.h"
#include "ShaderFormatRegistry.h"
#include "ShaderGenerationUtil.h"
#include "StaticParameterSet.h"
#include "Templates/FunctionFwd.h"
#include "TestHarness.h"

#include <string>
#include <vector>

namespace UE::MaterialBuild::Tests
{

#if PLATFORM_WINDOWS
static std::string AsStdString(FUtf8StringView Text)
{
	return std::string(reinterpret_cast<const char*>(Text.GetData()), Text.Len());
}

// Returns the text a key generator writes for what AppendPart appends.
static std::string KeyText(TFunctionRef<void(FShaderKeyGenerator&)> AppendPart)
{
	TUtf8StringBuilder<2048> Builder;
	{
		FShaderKeyGenerator KeyGen(Builder);
		AppendPart(KeyGen);
	}
	return AsStdString(Builder.ToView());
}

// A part of a key that differs between two processes whose keys have the same layout: a version, or what the process
// loaded of the engine config and console variables.
struct FKeyPart
{
	// Stands for the part in a masked key, as "<Name>".
	const char* Name;

	// The text right before the part. It stays in the masked key.
	std::string Prefix;

	// The text of the part, or empty when the part is whatever follows Prefix up to the next separator.
	std::string Text;
};

// Returns Key with each part replaced by its name. The parts are looked for in the order given, each after the one
// before it, so a part that moved or is gone fails here and the rest of the key is left as it is.
static std::string MaskKeyParts(const std::string& Key, const std::vector<FKeyPart>& Parts)
{
	std::string Masked;
	size_t Cursor = 0;
	for (const FKeyPart& Part : Parts)
	{
		const size_t Found = Key.find(Part.Prefix + Part.Text, Cursor);
		if (Found == std::string::npos)
		{
			FAIL_CHECK("The key has no " << Part.Name << " where its layout puts it: " << Key);
			break;
		}

		const size_t PartBegin = Found + Part.Prefix.size();
		const size_t PartEnd = Part.Text.empty() ? FMath::Min(Key.find('_', PartBegin), Key.size()) : PartBegin + Part.Text.size();
		Masked.append(Key, Cursor, PartBegin - Cursor);
		Masked.append("<").append(Part.Name).append(">");
		Cursor = PartEnd;
	}
	Masked.append(Key, Cursor, std::string::npos);
	return Masked;
}

// The D3D shader format the keys below are built for. Looking up the version of a shader format the process does not
// have is fatal: MaterialBuildTests links ShaderFormatD3D, but a test target built as a program, such as
// UnrealEditorTests, links no shader format modules.
static bool HasKeyShaderFormat()
{
	return UE::ShaderFormats::Find(LegacyShaderPlatformToShaderFormat(SP_PCD3D_SM6)) != nullptr;
}

TEST_CASE("MaterialBuild::MaterialShaderMapKey::KeyLayoutIsStable", "[MaterialBuild][MaterialShaderMapKey]")
{
	// Pins what the key is made of and in which order, with every version and every setting of the process masked out.
	// It does not fail when a version is bumped, a shader is edited, or a config value or console variable differs: those
	// change the key on purpose. It fails when a part is added, removed, moved or written differently, which gives every
	// material shader map a new key, so they are all compiled again. If that is intended, update the expected strings in
	// the same change; if it is not, the change must be fixed.
	if (!HasKeyShaderFormat())
	{
		SKIP("The D3D shader format is not linked into this test target; MaterialBuildTests runs this test");
	}

	const EShaderPlatform Platform = SP_PCD3D_SM6;
	FMaterialShaderMapId ShaderMapId;
	ShaderMapId.LayoutParams.InitializeForCurrent();
	const FConservativeShaderParameters ShaderParameters;

	std::vector<FKeyPart> Parts = {
		{ "MaterialShaderMapVersion", "MATSM_", "" },
		{ "ShaderFormatVersion", KeyText([Platform](FShaderKeyGenerator& KeyGen) { KeyGen.Append(LegacyShaderPlatformToShaderFormat(Platform)); KeyGen.AppendSeparator(); }), "" },
		{ "Globals", "", KeyText([Platform](FShaderKeyGenerator& KeyGen) { ShaderMapAppendKey(Platform, KeyGen); }) },
		{ "LayoutParams", "", KeyText([&ShaderMapId](FShaderKeyGenerator& KeyGen) { KeyGen << ShaderMapId.LayoutParams; }) },
		{ "ShaderMapContentLayout", "", KeyText([&ShaderMapId](FShaderKeyGenerator& KeyGen) { KeyGen.Append(GetShaderTypeLayoutHash(StaticGetTypeLayoutDesc<FMaterialShaderMapContent>(), ShaderMapId.LayoutParams)); }) },
		{ "AttributeDefinitions", "", KeyText([](FShaderKeyGenerator& KeyGen) { FMaterialAttributeDefinitions::AppendDDCKey(KeyGen); }) },
		{ "GBuffer", "", KeyText([Platform](FShaderKeyGenerator& KeyGen) { FShaderCompileUtilities::AppendGBufferDDCKey(Platform, KeyGen); }) },
		{ "TemplateHash", "_MatTransl_" + AsStdString(FTCHARToUTF8(FApp::GetProjectName())), "" },
		{ "TranslationVersion", "_", "" },
	};

	ShaderMapId.bUsingNewHLSLGenerator = false;
	const FUtf8String LegacyKey = GetMaterialShaderMapKeyString(ShaderMapId, ShaderParameters, Platform, false);
	CHECK(MaskKeyParts(AsStdString(LegacyKey), Parts) ==
		"MATSM_<MaterialShaderMapVersion>_PCD3D_SM6_<ShaderFormatVersion>_<Globals>"
		"00000000000000000000000000000000_High_SM5_<LayoutParams>0_0__<ShaderMapContentLayout>__0000003"
		"_EMH_af1349b9f5f9a1a6a0404dea36dcc9499bcb25c9adc112b7cc9a93cae41f3262_"
		"<AttributeDefinitions><GBuffer>_MatTransl_<TemplateHash>_<TranslationVersion>_");

	// The MIR key adds the MIR translation version and the settings MIR translation depends on.
	Parts.push_back({ "MIRVersion", "_MIRVer_", "" });
	Parts.push_back({ "MaxLoopIterations", "_MaxLoopIterations_", "" });
	Parts.push_back({ "ClampNearZeroDivisors", "_ClampNearZeroDivisors_", "" });

	ShaderMapId.bUsingNewHLSLGenerator = true;
	const FUtf8String MIRKey = GetMaterialShaderMapKeyString(ShaderMapId, ShaderParameters, Platform, false);
	CHECK(MaskKeyParts(AsStdString(MIRKey), Parts) ==
		"MATSM_<MaterialShaderMapVersion>_PCD3D_SM6_<ShaderFormatVersion>_<Globals>"
		"00000000000000000000000000000000_High_SM5_<LayoutParams>0_0__<ShaderMapContentLayout>__0000103"
		"_EMH_af1349b9f5f9a1a6a0404dea36dcc9499bcb25c9adc112b7cc9a93cae41f3262_"
		"<AttributeDefinitions><GBuffer>_MatTransl_<TemplateHash>_<TranslationVersion>_"
		"_MIRVer_<MIRVersion>__MaxLoopIterations_<MaxLoopIterations>__ClampNearZeroDivisors_<ClampNearZeroDivisors>_");
}

TEST_CASE("MaterialBuild::MaterialShaderMapKey::KeyFollowsItsInputs", "[MaterialBuild][MaterialShaderMapKey]")
{
	// What a key must do whatever its layout: the same inputs give the same key, and each input that selects different
	// shaders gives another one.
	if (!HasKeyShaderFormat())
	{
		SKIP("The D3D shader format is not linked into this test target; MaterialBuildTests runs this test");
	}

	const auto MakeKey = [](const FMaterialShaderMapId& ShaderMapId)
	{
		return GetMaterialShaderMapKeyString(ShaderMapId, FConservativeShaderParameters(), SP_PCD3D_SM6, false);
	};

	FMaterialShaderMapId BaseId;
	BaseId.LayoutParams.InitializeForCurrent();
	BaseId.QualityLevel = EMaterialQualityLevel::High;
	BaseId.FeatureLevel = ERHIFeatureLevel::SM5;
	const FUtf8String BaseKey = MakeKey(BaseId);

	CHECK(MakeKey(BaseId) == BaseKey);

	FMaterialShaderMapId Id = BaseId;

	SECTION("The quality level")
	{
		Id.QualityLevel = EMaterialQualityLevel::Low;
		CHECK(MakeKey(Id) != BaseKey);
	}

	SECTION("The feature level")
	{
		Id.FeatureLevel = ERHIFeatureLevel::ES3_1;
		CHECK(MakeKey(Id) != BaseKey);
	}

	SECTION("The base material")
	{
		Id.BaseMaterialPathHash = BaseId.BaseMaterialPathHash + 1;
		CHECK(MakeKey(Id) != BaseKey);
	}

	SECTION("The usage")
	{
		Id.Usage = EMaterialShaderMapUsage::LightmassExportEmissive;
		CHECK(MakeKey(Id) != BaseKey);
	}

	SECTION("A static switch")
	{
		FStaticParameterSet Parameters;
		Parameters.StaticSwitchParameters.Emplace(FMaterialParameterInfo(TEXT("Switch")), true, true, FGuid(1, 2, 3, 4));
		Id.UpdateFromParameterSet(Parameters);
		CHECK(MakeKey(Id) != BaseKey);
	}

	SECTION("The simplified ray tracing material")
	{
		Id.bSimplifiedRayTracingMaterial = !BaseId.bSimplifiedRayTracingMaterial;
		CHECK(MakeKey(Id) != BaseKey);
	}

	SECTION("The translator")
	{
		Id.bUsingNewHLSLGenerator = !BaseId.bUsingNewHLSLGenerator;
		CHECK(MakeKey(Id) != BaseKey);
	}

	SECTION("The neural network usage, with the MIR translator only")
	{
		// The shader types of the id are empty, so nothing but the version of the neural translation can tell the keys apart.
		FConservativeShaderParameters NeuralParameters;
		NeuralParameters.bIsUsedWithNeuralNetworks = true;
		const auto MakeNeuralKey = [&NeuralParameters](const FMaterialShaderMapId& ShaderMapId)
		{
			return GetMaterialShaderMapKeyString(ShaderMapId, NeuralParameters, SP_PCD3D_SM6, false);
		};
		Id.bUsingNewHLSLGenerator = false;
		CHECK(MakeNeuralKey(Id) == MakeKey(Id));
		Id.bUsingNewHLSLGenerator = true;
		CHECK(MakeNeuralKey(Id) != MakeKey(Id));
	}
}
#endif // PLATFORM_WINDOWS

TEST_CASE("MaterialBuild::MaterialShaderMapKey::RecordedKeyRoundTrips", "[MaterialBuild][MaterialShaderMapKey]")
{
	// What incremental cooks save of a shader map key and read back, without Engine.
	FMaterialShaderMapId ShaderMapId;
	ShaderMapId.LayoutParams.InitializeForCurrent();
	ShaderMapId.BaseMaterialPathHash = 0x1234;
	ShaderMapId.bUsingNewHLSLGenerator = true;
	FConservativeShaderParameters ShaderParameters;
	ShaderParameters.BlendMode = BLEND_Masked;
	ShaderParameters.bIsTwoSided = true;

	FCbWriter Writer;
	Writer.BeginObject();
	{
		FMaterialKeyGeneratorContext Context(Writer, SP_NumPlatforms);
		Context.RemoveFlags(EMaterialKeyInclude::Globals | EMaterialKeyInclude::UObjectData);
		RecordOrEmitMaterialShaderMapKey(Context, ShaderMapId, ShaderParameters);
	}
	Writer.EndObject();
	const FCbObject Saved = Writer.Save().AsObject();

	FMaterialShaderMapId LoadedId;
	FConservativeShaderParameters LoadedParameters;
	FMaterialKeyGeneratorContext Context(Saved, SP_NumPlatforms);
	Context.RemoveFlags(EMaterialKeyInclude::Globals | EMaterialKeyInclude::UObjectData);
	RecordOrEmitMaterialShaderMapKey(Context, LoadedId, LoadedParameters);

	REQUIRE(!Context.HasLoadError());
	CHECK(LoadedId.LayoutParams == ShaderMapId.LayoutParams);
	CHECK(LoadedId.BaseMaterialPathHash == 0x1234);
	CHECK(LoadedId.bUsingNewHLSLGenerator);
	CHECK(LoadedParameters.BlendMode == BLEND_Masked);
	CHECK(LoadedParameters.bIsTwoSided);
}

TEST_CASE("MaterialBuild::MaterialShaderMapKey::RestoreForcedDynamicStaticSwitches", "[MaterialBuild][MaterialShaderMapKey]")
{
	FStaticParameterSet Unfiltered;
	Unfiltered.StaticSwitchParameters.Emplace(FMaterialParameterInfo(TEXT("Switch")), true, true, FGuid(1, 2, 3, 4));

	SECTION("An id that lost a forced-dynamic switch gets it back")
	{
		FMaterialShaderMapId ShaderMapId;
		REQUIRE(ShaderMapId.GetStaticSwitchParameters().IsEmpty());
		RestoreForcedDynamicStaticSwitches(ShaderMapId, Unfiltered);
		REQUIRE(ShaderMapId.GetStaticSwitchParameters().Num() == 1);
		CHECK(ShaderMapId.GetStaticSwitchParameters()[0].ParameterInfo.Name == TEXT("Switch"));
		CHECK(ShaderMapId.GetStaticSwitchParameters()[0].Value);
	}

	SECTION("An id with every switch is left as it is")
	{
		// The id's switch differs in value from the unfiltered one, so an update would show.
		FStaticParameterSet IdParameters;
		IdParameters.StaticSwitchParameters.Emplace(FMaterialParameterInfo(TEXT("Switch")), false, true, FGuid(1, 2, 3, 4));
		FMaterialShaderMapId ShaderMapId;
		ShaderMapId.UpdateFromParameterSet(IdParameters);
		RestoreForcedDynamicStaticSwitches(ShaderMapId, Unfiltered);
		REQUIRE(ShaderMapId.GetStaticSwitchParameters().Num() == 1);
		CHECK_FALSE(ShaderMapId.GetStaticSwitchParameters()[0].Value);
	}
}

} // namespace UE::MaterialBuild::Tests

#endif // WITH_LOW_LEVEL_TESTS && WITH_EDITOR
