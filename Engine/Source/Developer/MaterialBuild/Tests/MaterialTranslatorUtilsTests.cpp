// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_LOW_LEVEL_TESTS && WITH_EDITOR

#include "HAL/IConsoleManager.h"
#include "Materials/MaterialDerivativeStatus.h"
#include "Materials/MaterialExpression.h"
#include "Materials/MaterialExternalCodeRegistry.h"
#include "Materials/Translation/MaterialCompatibility.h"
#include "Materials/Translation/MaterialTranslationQueries.h"
#include "Materials/Translation/MaterialSceneTextureTranslation.h"
#include "Materials/Translation/MaterialTextureKindTranslation.h"
#include "TestHarness.h"

namespace UE::MaterialBuild::Tests
{

// The translator utilities and the external code registry run in MaterialBuild without Engine: the LWC switch is
// MaterialBuild's own console variable, and the registry types keep their /Script/Engine paths, which the
// [/Script/Engine.MaterialExternalCodeCollection] config section and saved data name.
TEST_CASE("MaterialBuild::MaterialTranslatorUtils::BuiltWithoutEngine", "[MaterialBuild][MaterialTranslatorUtils]")
{
	using namespace MaterialTranslation;

	SECTION("LWC follows r.MaterialEditor.LWCEnabled")
	{
		IConsoleVariable* LWCEnabled = IConsoleManager::Get().FindConsoleVariable(TEXT("r.MaterialEditor.LWCEnabled"));
		REQUIRE(LWCEnabled != nullptr);
		const int32 Previous = LWCEnabled->GetInt();

		LWCEnabled->Set(0, ECVF_SetByCode);
		CHECK_FALSE(IsLWCEnabled());
		LWCEnabled->Set(1, ECVF_SetByCode);
		CHECK(IsLWCEnabled());

		LWCEnabled->Set(Previous, ECVF_SetByCode);
	}

	SECTION("Conversion tables")
	{
		CHECK(GetMaterialCommonBasis(TRANSFORMSOURCE_Tangent) == MCB_Tangent);
		CHECK(GetMaterialCommonBasis(TRANSFORMSOURCE_Instance) == MCB_Instance);
		CHECK(GetMaterialCommonBasis(TRANSFORM_World) == MCB_World);
		CHECK(GetMaterialCommonBasis(TRANSFORMPOSSOURCE_PeriodicWorld) == MCB_PeriodicWorld);
		CHECK(GetMaterialCommonBasis(TRANSFORMPOSSOURCE_FirstPersonTranslatedWorld) == MCB_FirstPerson);

		CHECK(IsFloatPowerOfTwo(4.0f));
		CHECK(IsFloatPowerOfTwo(0.25f));
		CHECK_FALSE(IsFloatPowerOfTwo(3.0f));

		CHECK(GetTexturePropertyValueType(MCT_VolumeTexture) == MCT_Float3);
		CHECK(GetTexturePropertyValueType(MCT_Texture2D) == MCT_Float2);

		// User scene textures stay symbolic so GenerateUserSceneTextureRemapHLSLDefines can remap them later.
		CHECK(SceneTextureIdToHLSLString(PPI_UserSceneTexture2) == TEXT("PPI_UserSceneTexture2"));
		CHECK(SceneTextureIdToHLSLString(PPI_SceneDepth) == FString::Printf(TEXT("%d"), (int32)PPI_SceneDepth));

		CHECK(GetWorldPositionInputName(EPositionOrigin::CameraRelative) == FName(TEXT("Translated World Position")));
		CHECK(GetWorldPositionTypeWithOrigin(EPositionOrigin::Absolute, false) == WPT_ExcludeAllShaderOffsets);
		CHECK(FCString::Strcmp(GetVTAddressMode(TA_Clamp), TEXT("VTADDRESSMODE_CLAMP")) == 0);
	}

	SECTION("Registry types keep their Engine paths")
	{
		CHECK(UMaterialBuiltinCollection::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialBuiltinCollection"));
		CHECK(FMaterialExternalCodeDeclaration::StaticStruct()->GetPathName() == TEXT("/Script/Engine.MaterialExternalCodeDeclaration"));
		CHECK(FMaterialExternalCodeEnvironmentDefine::StaticStruct()->GetPathName() == TEXT("/Script/Engine.MaterialExternalCodeEnvironmentDefine"));
		CHECK(StaticEnum<EMaterialValueTypeBridge>()->GetPathName() == TEXT("/Script/Engine.EMaterialValueTypeBridge"));
		CHECK(StaticEnum<EDerivativeStatus>()->GetPathName() == TEXT("/Script/Engine.EDerivativeStatus"));

		CHECK(IsDerivativeValid(EDerivativeStatus::Zero));
		CHECK_FALSE(IsDerivativeValid(EDerivativeStatus::NotValid));

		CHECK(MaterialExternalCodeRegistry::Get().FindExternalCode(FName(TEXT("NoSuchExternalCode"))) == nullptr);
		CHECK(MaterialExternalCodeRegistry::Get().GetExternalViewPropertyCode(MEVP_NearPlane).EnumValue == MEVP_NearPlane);
	}
}

} // namespace UE::MaterialBuild::Tests

#endif // WITH_LOW_LEVEL_TESTS && WITH_EDITOR
