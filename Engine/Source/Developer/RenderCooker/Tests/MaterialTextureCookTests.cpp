// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// A textured material in the cooker process without Engine: its texture coordinate and texture sample expressions load with
// their classes, with the engine's default texture when they were saved with it, and the cook compiles the graph with them.

#if WITH_LOW_LEVEL_TESTS && WITH_EDITOR

#include "MaterialCookFixture.h"
#include "MaterialShared.h"
#include "Materials/IMaterialBuildEngineHost.h"
#include "Materials/IMaterialCookHost.h"
#include "Materials/Material.h"
#include "Engine/Texture2D.h"
#include "Materials/MaterialEditorBuildData.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialExpressionTextureBase.h"
#include "Materials/MaterialExpressionTextureCoordinate.h"
#include "Materials/MaterialExpressionTextureSample.h"
#include "Materials/MaterialExpressionTextureSampleParameter2D.h"
#include "Materials/MaterialExpressionTextureSampleParameterCube.h"
#include "Materials/MaterialExpressionTextureSampleParameterVolume.h"
#include "Materials/Translation/MaterialTranslator.h"
#include "Misc/OutputDevice.h"
#include "Misc/ScopeLock.h"
#include "RenderCooker/TextureBuildData.h"
#include "RenderCookerTestShaders.h"
#include "RenderUtils.h"
#include "RHIStrings.h"
#include "TestHarness.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectHash.h"

namespace UE::Cook::Tests::MaterialTextureCook
{
namespace
{

// Collects the error lines logged while it lives.
class FErrorLines final : public FOutputDevice
{
public:
	FErrorLines()
	{
		// Lines queued before it lives belong to earlier work.
		GLog->FlushThreadedLogs();
		GLog->AddOutputDevice(this);
	}

	virtual ~FErrorLines() override
	{
		GLog->RemoveOutputDevice(this);
	}

	virtual void Serialize(const TCHAR* Text, ELogVerbosity::Type Verbosity, const FName& Category) override
	{
		if ((Verbosity & ELogVerbosity::VerbosityMask) == ELogVerbosity::Error)
		{
			FScopeLock Lock(&Mutex);
			Lines.Add(Text);
		}
	}

	virtual bool CanBeUsedOnAnyThread() const override
	{
		return true;
	}

	TArray<FString> Get() const
	{
		GLog->FlushThreadedLogs();
		FScopeLock Lock(&Mutex);
		return Lines;
	}

private:
	mutable FCriticalSection Mutex;
	TArray<FString> Lines;
};

// A material resource kept out of the translation DDC, so every translation runs the translator.
class FTranslatedMaterialResource final : public FMaterialResource
{
public:
	virtual bool IsPersistent() const override { return false; }
};

} // namespace

TEST_CASE("RenderCooker::MaterialTextureCook::A textured material loads and cooks without Engine", "[RenderCooker][Materials]")
{
	FMaterialCookFixture Fixture;
	UPackage* Package = Fixture.NewPackage(TEXT("M_Textured"));
	UMaterial* Material = Fixture.NewAsset<UMaterial>(*Package, TEXT("M_Textured"));
	REQUIRE(Material);

	// Base color samples a texture of the package at the second UV channel, tiled.
	UTexture2D* Texture = NewObject<UTexture2D>(Package, TEXT("T_Color"), RF_Public);
	Texture->SRGB = true;
	UMaterialExpressionTextureCoordinate* Coordinate = NewObject<UMaterialExpressionTextureCoordinate>(Material, TEXT("Coordinate"));
	Coordinate->CoordinateIndex = 1;
	Coordinate->UTiling = 2.f;
	UMaterialExpressionTextureSample* Sample = NewObject<UMaterialExpressionTextureSample>(Material, TEXT("Sample"));
	Sample->Texture = Texture;
	Sample->SamplerType = SAMPLERTYPE_Color;
	Sample->Coordinates.Connect(0, Coordinate);
	Sample->MipValueMode = TMVM_MipLevel;
	Sample->ConstMipValue = 2;
	UMaterialEditorOnlyData* EditorOnlyData = Material->GetEditorOnlyData();
	REQUIRE(EditorOnlyData);
	EditorOnlyData->ExpressionCollection.Expressions = { Coordinate, Sample };
	EditorOnlyData->BaseColor.Connect(0, Sample);

	UMaterial* Loaded = Fixture.SaveAndReload<UMaterial>(*Package, TEXT("M_Textured"));
	REQUIRE(Loaded);
	CHECK(Loaded->GetPartial<FMaterialBuildData>().GetExpressions().Num() == 2);
	UMaterialExpressionTextureCoordinate* LoadedCoordinate = FindObject<UMaterialExpressionTextureCoordinate>(Loaded, TEXT("Coordinate"));
	UMaterialExpressionTextureSample* LoadedSample = FindObject<UMaterialExpressionTextureSample>(Loaded, TEXT("Sample"));
	REQUIRE(LoadedCoordinate);
	REQUIRE(LoadedSample);
	CHECK(LoadedSample->Texture == FindObject<UTexture2D>(Loaded->GetPackage(), TEXT("T_Color")));
	CHECK(LoadedSample->Texture != nullptr);
	CHECK(LoadedSample->SamplerType == SAMPLERTYPE_Color);
	CHECK(LoadedCoordinate->CoordinateIndex == 1);
	CHECK(LoadedCoordinate->UTiling == 2.f);
	CHECK(LoadedSample->Coordinates.Expression == LoadedCoordinate);
	CHECK(LoadedSample->MipValueMode == TMVM_MipLevel);
	CHECK(LoadedSample->ConstMipValue == 2);
	CHECK(Loaded->GetEditorOnlyData()->BaseColor.Expression == LoadedSample);

	// The cook starts compiling the graph without an error and caches its resources.
	UE::Materials::IMaterialCookHost& Host = UE::Materials::GetMaterialCookHost();
	const ITargetPlatform* TargetPlatform = GetTestTargetPlatform();
	REQUIRE(TargetPlatform);
	FErrorLines Errors;
	Host.Material_BeginCacheForCookedPlatformData(*Loaded, TargetPlatform);
	INFO(TCHAR_TO_UTF8(*FString::Join(Errors.Get(), TEXT("\n"))));
	CHECK(Errors.Get().IsEmpty());
	TArray<const FMaterialResource*, TInlineAllocator<4>> Resources;
	Host.GetCookedCacheMaterialResources(*Loaded, Resources);
	CHECK_FALSE(Resources.IsEmpty());
	Host.Material_ClearAllCachedCookedPlatformData(*Loaded);
}

// Saved texture expressions only write a texture that differs from the engine's default, the one their class default objects
// hold with Engine. The cooker's steps load that default before any content, so content saved with it loads with it here too,
// and a save here leaves out the same textures as the editor's.
TEST_CASE("RenderCooker::MaterialTextureCook::A texture expression saved with the default texture loads and cooks with it", "[RenderCooker][Materials]")
{
	IMaterialBuildEngineHost& EngineHost = UE::MaterialBuild::GetEngineHost();
	UTexture* const DefaultTexture2D = EngineHost.GetMaterialExpressionDefaultTexture(EMaterialExpressionDefaultTexture::Texture2D);
	UTexture* const DefaultTextureCube = EngineHost.GetMaterialExpressionDefaultTexture(EMaterialExpressionDefaultTexture::TextureCube);
	UTexture* const DefaultVolumeTexture = EngineHost.GetMaterialExpressionDefaultTexture(EMaterialExpressionDefaultTexture::VolumeTexture);
	REQUIRE(DefaultTexture2D);
	REQUIRE(DefaultTextureCube);
	REQUIRE(DefaultVolumeTexture);
	CHECK(DefaultVolumeTexture->GetPathName() == TEXT("/Engine/EngineResources/DefaultVolumeTexture.DefaultVolumeTexture"));

	// The class default objects were built before the step ran, and it gave them the texture, as Engine does.
	CHECK(GetDefault<UMaterialExpressionTextureSampleParameter2D>()->Texture == DefaultTexture2D);
	CHECK(GetDefault<UMaterialExpressionTextureSampleParameterCube>()->Texture == DefaultTextureCube);
	CHECK(GetDefault<UMaterialExpressionTextureSampleParameterVolume>()->Texture == DefaultVolumeTexture);

	// Every texture expression class default object holds what a new expression starts with, and a second call changes nothing.
	EngineHost.LoadMaterialExpressionDefaultTextures();
	CHECK(EngineHost.GetMaterialExpressionDefaultTexture(EMaterialExpressionDefaultTexture::Texture2D) == DefaultTexture2D);
	CHECK(EngineHost.GetMaterialExpressionDefaultTexture(EMaterialExpressionDefaultTexture::TextureCube) == DefaultTextureCube);
	CHECK(EngineHost.GetMaterialExpressionDefaultTexture(EMaterialExpressionDefaultTexture::VolumeTexture) == DefaultVolumeTexture);
	CHECK(GetDefault<UMaterialExpressionTextureSampleParameterVolume>()->Texture == DefaultVolumeTexture);
	TArray<UClass*> TextureClasses;
	GetDerivedClasses(UMaterialExpressionTextureBase::StaticClass(), TextureClasses);
	int32 NumWithDefaultTexture = 0;
	for (UClass* Class : TextureClasses)
	{
		if (Class->HasAnyClassFlags(CLASS_Abstract | CLASS_Deprecated | CLASS_NewerVersionExists))
		{
			continue;
		}
		const UMaterialExpressionTextureBase* DefaultObject = CastChecked<UMaterialExpressionTextureBase>(Class->GetDefaultObject());
		const UMaterialExpressionTextureBase* Constructed = NewObject<UMaterialExpressionTextureBase>(GetTransientPackage(), Class, NAME_None, RF_Transient);
		INFO(TCHAR_TO_UTF8(*Class->GetName()));
		CHECK(DefaultObject->Texture == Constructed->Texture);
		NumWithDefaultTexture += DefaultObject->Texture == DefaultTexture2D || DefaultObject->Texture == DefaultTextureCube ? 1 : 0;
	}
	// Texture Sample Parameter 2D, SubUV, Cube, Antialiased Texture Mask, Texture Object and Texture Object Parameter.
	CHECK(NumWithDefaultTexture >= 6);

	FMaterialCookFixture Fixture;
	UPackage* Package = Fixture.NewPackage(TEXT("M_DefaultTexture"));
	UMaterial* Material = Fixture.NewAsset<UMaterial>(*Package, TEXT("M_DefaultTexture"));
	REQUIRE(Material);
	UMaterialExpressionTextureSampleParameter2D* Sample = NewObject<UMaterialExpressionTextureSampleParameter2D>(Material, TEXT("Sample"));
	Sample->ParameterName = TEXT("Color");
	UMaterialExpressionTextureSampleParameterCube* Cube = NewObject<UMaterialExpressionTextureSampleParameterCube>(Material, TEXT("Cube"));
	Cube->ParameterName = TEXT("Cube");
	UMaterialExpressionTextureSampleParameter2D* Cleared = NewObject<UMaterialExpressionTextureSampleParameter2D>(Material, TEXT("Cleared"));
	Cleared->ParameterName = TEXT("Cleared");
	CHECK(Sample->Texture == DefaultTexture2D);
	CHECK(Cube->Texture == DefaultTextureCube);
	Cleared->Texture = nullptr;
	UMaterialEditorOnlyData* EditorOnlyData = Material->GetEditorOnlyData();
	REQUIRE(EditorOnlyData);
	EditorOnlyData->ExpressionCollection.Expressions = { Sample, Cube, Cleared };
	EditorOnlyData->BaseColor.Connect(0, Sample);

	// A save writes the properties that differ from the archetype, the class default object. As in the editor, the default
	// texture is left out and the cleared one is written as none.
	const FProperty* TextureProperty = UMaterialExpressionTextureBase::StaticClass()->FindPropertyByName(TEXT("Texture"));
	REQUIRE(TextureProperty);
	CHECK(Sample->GetArchetype() == GetDefault<UMaterialExpressionTextureSampleParameter2D>());
	CHECK(TextureProperty->Identical_InContainer(Sample, Sample->GetArchetype()));
	CHECK(TextureProperty->Identical_InContainer(Cube, Cube->GetArchetype()));
	CHECK_FALSE(TextureProperty->Identical_InContainer(Cleared, Cleared->GetArchetype()));

	UMaterial* Loaded = Fixture.SaveAndReload<UMaterial>(*Package, TEXT("M_DefaultTexture"));
	REQUIRE(Loaded);

	UMaterialExpressionTextureSampleParameter2D* LoadedSample = FindObject<UMaterialExpressionTextureSampleParameter2D>(Loaded, TEXT("Sample"));
	UMaterialExpressionTextureSampleParameterCube* LoadedCube = FindObject<UMaterialExpressionTextureSampleParameterCube>(Loaded, TEXT("Cube"));
	UMaterialExpressionTextureSampleParameter2D* LoadedCleared = FindObject<UMaterialExpressionTextureSampleParameter2D>(Loaded, TEXT("Cleared"));
	REQUIRE(LoadedSample);
	REQUIRE(LoadedCube);
	REQUIRE(LoadedCleared);
	CHECK(LoadedSample->Texture == DefaultTexture2D);
	CHECK(LoadedCube->Texture == DefaultTextureCube);
	CHECK(LoadedCleared->Texture == nullptr);

	// The MIR translator, the only one without Engine, translates the graph that samples the default texture. A sample
	// without a texture fails to translate.
	{
		const TArray<FName> Formats = GetTestShaderFormats();
		REQUIRE_FALSE(Formats.IsEmpty());
		FTranslatedMaterialResource Resource;
		Resource.SetMaterial(Loaded, nullptr, ShaderFormatToLegacyShaderPlatform(Formats[0]), EMaterialQualityLevel::High);
		FStaticParameterSet StaticParameters;
		Resource.GetStaticParameterSet(StaticParameters);
		FMaterialShaderMapId ShaderMapId;
		Resource.BuildShaderMapId(ShaderMapId, nullptr);
		ShaderMapId.bUsingNewHLSLGenerator = true;
		FMaterialCompilationOutput CompilationOutput;
		TRefCountPtr<FSharedShaderCompilerEnvironment> MaterialEnvironment;
		const bool bTranslated = MaterialTranslation::TranslateMaterial(Resource, ShaderMapId, StaticParameters, nullptr, CompilationOutput, MaterialEnvironment);
		INFO(TCHAR_TO_UTF8(*FString::Join(Resource.GetCompileErrors(), TEXT(" | "))));
		REQUIRE(bTranslated);
		CHECK(Resource.GetCompileErrors().IsEmpty());
		REQUIRE(MaterialEnvironment.IsValid());
		CHECK(MaterialEnvironment->IncludeVirtualPathToContentsMap.Contains(TEXT("/Engine/Generated/Material.ush")));
	}

	// The cook starts caching the material's resources without an error.
	UE::Materials::IMaterialCookHost& Host = UE::Materials::GetMaterialCookHost();
	const ITargetPlatform* TargetPlatform = GetTestTargetPlatform();
	REQUIRE(TargetPlatform);
	FErrorLines Errors;
	Host.Material_BeginCacheForCookedPlatformData(*Loaded, TargetPlatform);
	INFO(TCHAR_TO_UTF8(*FString::Join(Errors.Get(), TEXT("\n"))));
	CHECK(Errors.Get().IsEmpty());
	TArray<const FMaterialResource*, TInlineAllocator<4>> Resources;
	Host.GetCookedCacheMaterialResources(*Loaded, Resources);
	CHECK_FALSE(Resources.IsEmpty());
	Host.Material_ClearAllCachedCookedPlatformData(*Loaded);
}

// Virtual textures share a stack only if their source images have the same aspect ratio. Catches a translation that reads no
// source size in this process, and so puts textures of different shapes in one stack.
TEST_CASE("RenderCooker::MaterialTextureCook::Virtual textures share a stack only with the same aspect ratio", "[RenderCooker][Materials]")
{
	REQUIRE(GetTestTargetPlatform());
	const TArray<FName> Formats = GetTestShaderFormats();
	REQUIRE_FALSE(Formats.IsEmpty());
	const EShaderPlatform Platform = ShaderFormatToLegacyShaderPlatform(Formats[0]);
	REQUIRE(UseVirtualTexturing(Platform));

	const auto CountLookups = [Platform](FIntPoint FirstSize, FIntPoint SecondSize)
	{
		const TStrongObjectPtr<UMaterial> Material(NewObject<UMaterial>(GetTransientPackage()));
		UMaterialEditorOnlyData* EditorOnlyData = Material->GetEditorOnlyData();
		const auto AddSample = [&Material, EditorOnlyData](FIntPoint Size, FExpressionInput& Input)
		{
			UTexture2D* Texture = NewObject<UTexture2D>(Material.Get());
			Texture->GetPartial<FTextureBuildData>().Source.Init(Size.X, Size.Y, 1, 1, TSF_BGRA8);
			Texture->SRGB = true;
			Texture->VirtualTextureStreaming = true;
			UMaterialExpressionTextureSample* Sample = NewObject<UMaterialExpressionTextureSample>(Material.Get());
			Sample->Material = Material.Get();
			Sample->Texture = Texture;
			Sample->SamplerType = SAMPLERTYPE_VirtualColor;
			EditorOnlyData->ExpressionCollection.AddExpression(Sample);
			Input.Connect(0, Sample);
		};
		AddSample(FirstSize, EditorOnlyData->BaseColor);
		AddSample(SecondSize, EditorOnlyData->EmissiveColor);
		Material->UpdateCachedExpressionData();

		FTranslatedMaterialResource Resource;
		Resource.SetMaterial(Material.Get(), nullptr, Platform, EMaterialQualityLevel::High);
		FStaticParameterSet StaticParameters;
		Resource.GetStaticParameterSet(StaticParameters);
		FMaterialShaderMapId ShaderMapId;
		Resource.BuildShaderMapId(ShaderMapId, nullptr);
		ShaderMapId.bUsingNewHLSLGenerator = true;
		FMaterialCompilationOutput CompilationOutput;
		TRefCountPtr<FSharedShaderCompilerEnvironment> MaterialEnvironment;
		const bool bTranslated = MaterialTranslation::TranslateMaterial(Resource, ShaderMapId, StaticParameters, nullptr, CompilationOutput, MaterialEnvironment);
		INFO(TCHAR_TO_UTF8(*FString::Join(Resource.GetCompileErrors(), TEXT(" | "))));
		REQUIRE(bTranslated);
		return int32(CompilationOutput.EstimatedNumVirtualTextureLookups);
	};

	// Each stack has one lookup for the pixel stage and one for the compute stage.
	CHECK(CountLookups(FIntPoint(8, 8), FIntPoint(4, 4)) == 2);
	CHECK(CountLookups(FIntPoint(8, 8), FIntPoint(8, 4)) == 4);
}

} // namespace UE::Cook::Tests::MaterialTextureCook

#endif // WITH_LOW_LEVEL_TESTS && WITH_EDITOR
