// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// Bakes curve atlases in the editor, saves and loads them, in a process without Engine.

#if WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION

#include "Curves/CurveAtlasEditorData.h"
#include "Curves/CurveLinearColor.h"
#include "Curves/CurveLinearColorAtlas.h"
#include "HAL/FileManager.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "RenderCooker/TextureBuildData.h"
#include "TestHarness.h"
#include "UObject/Class.h"
#include "UObject/GarbageCollection.h"
#include "UObject/Package.h"
#include "UObject/SavePackage.h"
#include "UObject/UnrealType.h"
#include "UObject/UObjectHash.h"

namespace UE::Cook::Tests
{

static void SetConstantColor(UCurveLinearColor& Curve, const FLinearColor& Color)
{
	for (FRichCurve& Channel : Curve.FloatCurves)
	{
		Channel.Reset();
	}
	Curve.FloatCurves[0].AddKey(0.0f, Color.R);
	Curve.FloatCurves[1].AddKey(0.0f, Color.G);
	Curve.FloatCurves[2].AddKey(0.0f, Color.B);
	Curve.FloatCurves[3].AddKey(0.0f, Color.A);
}

static bool RowHasColor(UCurveLinearColorAtlas& Atlas, int32 Row, const FLinearColor& Color)
{
	FTextureSource& Source = Atlas.GetPartial<FTextureBuildData>().Source;
	const int32 Width = Source.GetSizeX();
	const FFloat16Color* Pixels = reinterpret_cast<const FFloat16Color*>(Source.LockMipReadOnly(0));
	if (Pixels == nullptr)
	{
		return false;
	}
	bool bMatches = Row < Source.GetSizeY();
	for (int32 X = 0; bMatches && X < Width; ++X)
	{
		bMatches = Pixels[Row * Width + X].GetFloats().Equals(Color, 0.01f);
	}
	Source.UnlockMip(0);
	return bMatches;
}

static FLinearColor TexelColor(UCurveLinearColorAtlas& Atlas, int32 Row, int32 X)
{
	FTextureSource& Source = Atlas.GetPartial<FTextureBuildData>().Source;
	const FFloat16Color* Pixels = reinterpret_cast<const FFloat16Color*>(Source.LockMipReadOnly(0));
	if (Pixels == nullptr)
	{
		return FLinearColor::Transparent;
	}
	const FLinearColor Color = Pixels[Row * Source.GetSizeX() + X].GetFloats();
	Source.UnlockMip(0);
	return Color;
}

static void NotifyPropertyChanged(UObject& Object, FName PropertyName)
{
	FPropertyChangedEvent Event(FindFProperty<FProperty>(Object.GetClass(), PropertyName));
	Object.PostEditChangeProperty(Event);
}

static void ReleasePackage(UPackage& Package)
{
	ForEachObjectWithPackage(&Package, [](UObject* Object)
		{
			Object->ClearFlags(RF_Public | RF_Standalone);
			return true;
		});
}

TEST_CASE("RenderCooker::A curve atlas declares the editor-only data it constructs on load", "[RenderCooker][Textures]")
{
	// Atlases saved before the curves moved create the editor-only data on load, so the cook must know the atlas constructs it
	TArray<FTopLevelAssetPath> ConstructClasses;
	UCurveLinearColorAtlas::StaticClass()->CallDeclareConstructClasses(ConstructClasses);
	CHECK(ConstructClasses.Contains(FTopLevelAssetPath(UCurveLinearColorAtlasEditorOnlyData::StaticClass())));
}

TEST_CASE("RenderCooker::A curve atlas class default finds no curves", "[RenderCooker][Textures]")
{
	// Class defaults have no editor-only data, so lookups on them find nothing instead of asserting
	const UCurveLinearColorAtlas* Default = GetDefault<UCurveLinearColorAtlas>();
	const UCurveLinearColor* Curve = GetDefault<UCurveLinearColor>();
	int32 Index = 0;
	CHECK_FALSE(Default->GetEditorCurveIndex(Curve, Index));
	CHECK(Index == INDEX_NONE);
	CHECK(Default->GetGradientCurves().IsEmpty());
}

TEST_CASE("RenderCooker::A curve atlas bakes its curves, follows their edits and bakes again on load", "[RenderCooker][Textures]")
{
	const FString RootDir = FPaths::ProjectIntermediateDir() / TEXT("CurveAtlasTests") / FGuid::NewGuid().ToString();
	const FString ContentDir = RootDir / TEXT("Content/");
	const TCHAR* MountPoint = TEXT("/CurveAtlasTests/");
	FPackageName::RegisterMountPoint(MountPoint, ContentDir);
	ON_SCOPE_EXIT
	{
		FPackageName::UnRegisterMountPoint(MountPoint, ContentDir);
		IFileManager::Get().DeleteDirectory(*RootDir, false, true);
	};

	const FString PackageName = TEXT("/CurveAtlasTests/Atlas");
	UPackage* Package = CreatePackage(*PackageName);
	UCurveLinearColor* Red = NewObject<UCurveLinearColor>(Package, TEXT("Red"), RF_Public | RF_Standalone);
	UCurveLinearColor* Blue = NewObject<UCurveLinearColor>(Package, TEXT("Blue"), RF_Public | RF_Standalone);
	SetConstantColor(*Red, FLinearColor::Red);
	SetConstantColor(*Blue, FLinearColor::Blue);
	UCurveLinearColorAtlas* Atlas = NewObject<UCurveLinearColorAtlas>(Package, TEXT("Atlas"), RF_Public | RF_Standalone);
	FCurveAtlasEditorData& EditorData = Atlas->GetPartial<FCurveAtlasEditorData>();
	FTextureBuildData& BuildData = Atlas->GetPartial<FTextureBuildData>();

	// The atlas keeps the /Script/Engine path it had before it moved out of Engine (ScriptPackage=Engine), and Curves constructs
	// the curve classes there too, so saved atlases and the curves they reference load without redirects
	CHECK(Atlas->GetClass()->GetPathName() == TEXT("/Script/Engine.CurveLinearColorAtlas"));
	CHECK(FindObject<UClass>(nullptr, TEXT("/Script/RenderAssets.CurveLinearColorAtlas")) == nullptr);

	// Each row is one curve, so mips would blend neighboring curves
	CHECK(BuildData.MipGenSettings.GetValue() == TMGS_NoMipmaps);
	CHECK(!EditorData.bDisableAllAdjustments);
	CHECK(EditorData.TextureSize == 256);

	// The texture build host passes an edit of the atlas to its editor data, which bakes one texture-width row per curve
	EditorData.TextureSize = 4;
	Atlas->GetGradientCurves() = { Red, Blue };
	NotifyPropertyChanged(*Atlas->EditorOnlyData, GET_MEMBER_NAME_CHECKED(UCurveLinearColorAtlasEditorOnlyData, GradientCurves));
	CHECK(FIntPoint(BuildData.Source.GetSizeX(), BuildData.Source.GetSizeY()) == FIntPoint(4, 2));
	CHECK(RowHasColor(*Atlas, 0, FLinearColor::Red));
	CHECK(RowHasColor(*Atlas, 1, FLinearColor::Blue));

	int32 Index = INDEX_NONE;
	float Position = -1.0f;
	CHECK(Atlas->GetEditorCurveIndex(Blue, Index));
	CHECK(Index == 1);
	CHECK(Atlas->GetEditorCurvePosition(Blue, Position));
	CHECK(Position == 1.0f);
	UCurveLinearColor* Other = NewObject<UCurveLinearColor>();
	CHECK(!Atlas->GetEditorCurveIndex(Other, Index));
	CHECK(Index == INDEX_NONE);
	CHECK(!Atlas->GetEditorCurvePosition(Other, Position));
	CHECK(Position == 0.0f);

	// The runtime lookups use the curves when they're loaded
	CHECK(Atlas->GetCurveIndex(Blue, Index));
	CHECK(Index == 1);
	CHECK(Atlas->GetCurvePosition(Blue, Position));
	CHECK(Position == 1.0f);
	CHECK(!Atlas->GetCurvePosition(Other, Position));
	CHECK(Position == 0.0f);

	// Editing a curve bakes its row again
	SetConstantColor(*Red, FLinearColor::Green);
	Red->OnUpdateCurve.Broadcast(Red, EPropertyChangeType::ValueSet);
	CHECK(RowHasColor(*Atlas, 0, FLinearColor::Green));

	// Disabling the adjustments resets and locks them through the texture build host; enabling them restores them
	BuildData.AdjustBrightness = 2.0f;
	EditorData.bDisableAllAdjustments = true;
	NotifyPropertyChanged(*Atlas, GET_MEMBER_NAME_CHECKED(FCurveAtlasEditorData, bDisableAllAdjustments));
	CHECK(BuildData.AdjustBrightness == 1.0f);
	const FProperty* AdjustBrightnessProperty = FindFProperty<FProperty>(UCurveLinearColorAtlas::StaticClass(), GET_MEMBER_NAME_CHECKED(FTextureBuildData, AdjustBrightness));
	REQUIRE(AdjustBrightnessProperty != nullptr);
	CHECK(!Atlas->CanEditChange(AdjustBrightnessProperty));
	EditorData.bDisableAllAdjustments = false;
	NotifyPropertyChanged(*Atlas, GET_MEMBER_NAME_CHECKED(FCurveAtlasEditorData, bDisableAllAdjustments));
	CHECK(BuildData.AdjustBrightness == 2.0f);
	CHECK(Atlas->CanEditChange(AdjustBrightnessProperty));

	// A curve removed from the atlas stops notifying it
	Atlas->GetGradientCurves() = { Blue };
	Red->OnUpdateCurve.Broadcast(Red, EPropertyChangeType::ValueSet);
	CHECK(!Red->OnUpdateCurve.IsBoundToObject(Atlas));
	Atlas->GetGradientCurves() = { Red, Blue };
	NotifyPropertyChanged(*Atlas->EditorOnlyData, GET_MEMBER_NAME_CHECKED(UCurveLinearColorAtlasEditorOnlyData, GradientCurves));

	EditorData.bDisableAllAdjustments = true;
	NotifyPropertyChanged(*Atlas, GET_MEMBER_NAME_CHECKED(FCurveAtlasEditorData, bDisableAllAdjustments));
	// The saved texture source keeps the blue row, so only a bake on load shows the black curve
	SetConstantColor(*Blue, FLinearColor::Black);
	const FString Filename = FPackageName::LongPackageNameToFilename(PackageName, FPackageName::GetAssetPackageExtension());
	FSavePackageArgs SaveArgs;
	SaveArgs.TopLevelFlags = RF_Standalone;
	REQUIRE(UPackage::SavePackage(Package, nullptr, *Filename, SaveArgs));

	// The load below has to come from the file
	const TWeakObjectPtr<UCurveLinearColorAtlas> Saved = Atlas;
	ReleasePackage(*Package);
	Package->MarkAsGarbage();
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	REQUIRE(!Saved.IsValid());

	UCurveLinearColorAtlas* Loaded = LoadObject<UCurveLinearColorAtlas>(nullptr, *(PackageName + TEXT(".Atlas")));
	REQUIRE(Loaded != nullptr);
	ON_SCOPE_EXIT
	{
		ReleasePackage(*Loaded->GetPackage());
	};
	CHECK(Loaded->GetPartial<FCurveAtlasEditorData>().bDisableAllAdjustments);
	CHECK(Loaded->GetPartial<FCurveAtlasEditorData>().TextureSize == 4);
	CHECK(Loaded->GetPartial<FTextureBuildData>().Source.GetSizeX() == 4);
	REQUIRE(Loaded->GetGradientCurves().Num() == 2);
	CHECK(RowHasColor(*Loaded, 0, FLinearColor::Green));
	CHECK(RowHasColor(*Loaded, 1, FLinearColor::Black));

	// A loaded atlas follows the edits of its curves
	UCurveLinearColor* LoadedBlue = Loaded->GetGradientCurves()[1];
	SetConstantColor(*LoadedBlue, FLinearColor::White);
	LoadedBlue->OnUpdateCurve.Broadcast(LoadedBlue, EPropertyChangeType::ValueSet);
	CHECK(RowHasColor(*Loaded, 1, FLinearColor::White));

	// Without its curves, as in a cooked game, the atlas finds a curve's row by the path name it saved
	{
		TArray<TObjectPtr<UCurveLinearColor>> LoadedCurves = MoveTemp(Loaded->GetGradientCurves());
		Loaded->GetGradientCurves().Reset();
		ON_SCOPE_EXIT
		{
			Loaded->GetGradientCurves() = MoveTemp(LoadedCurves);
		};
		CHECK(Loaded->GetCurveIndex(LoadedBlue, Index));
		CHECK(Index == 1);
		CHECK(Loaded->GetCurvePosition(LoadedBlue, Position));
		CHECK(Position == 1.0f);
		CHECK(!Loaded->GetCurvePosition(NewObject<UCurveLinearColor>(), Position));
		CHECK(Position == 0.0f);
		CHECK(!Loaded->GetCurveIndex(nullptr, Index));
		CHECK(Index == INDEX_NONE);
	}

	// A cooked atlas keeps its rows on load: its curves are editor-only data, so a bake would have nothing to draw
	SetConstantColor(*LoadedBlue, FLinearColor::Red);
	UPackage* LoadedPackage = Loaded->GetPackage();
	LoadedPackage->SetPackageFlags(PKG_Cooked);
	Loaded->GetPartial<FCurveAtlasEditorData>().BindCurvesAndUpdateTextures();
	LoadedPackage->ClearPackageFlags(PKG_Cooked);
	CHECK(RowHasColor(*Loaded, 1, FLinearColor::White));
	Loaded->GetPartial<FCurveAtlasEditorData>().BindCurvesAndUpdateTextures();
	CHECK(RowHasColor(*Loaded, 1, FLinearColor::Red));

	// A row samples its curve evenly from time 0 at the first texel to time 1 at the last one. It uses the curve's own color
	// adjustments, unless the atlas disables all adjustments. A new curve ramps from black at time 0 to white at time 1
	UCurveLinearColor* Ramp = NewObject<UCurveLinearColor>();
	Ramp->AdjustBrightness = 0.5f;
	UCurveLinearColorAtlas* RampAtlas = NewObject<UCurveLinearColorAtlas>();
	FCurveAtlasEditorData& RampEditorData = RampAtlas->GetPartial<FCurveAtlasEditorData>();
	RampEditorData.TextureSize = 4;
	RampAtlas->GetGradientCurves() = { Ramp };
	NotifyPropertyChanged(*RampAtlas->EditorOnlyData, GET_MEMBER_NAME_CHECKED(UCurveLinearColorAtlasEditorOnlyData, GradientCurves));
	REQUIRE(RampAtlas->GetPartial<FTextureBuildData>().Source.GetSizeX() == 4);
	CHECK(TexelColor(*RampAtlas, 0, 0).Equals(FLinearColor::Black, 0.01f));
	CHECK(TexelColor(*RampAtlas, 0, 1).Equals(FLinearColor(1.0f / 6.0f, 1.0f / 6.0f, 1.0f / 6.0f, 1.0f), 0.01f));
	CHECK(TexelColor(*RampAtlas, 0, 3).Equals(FLinearColor(0.5f, 0.5f, 0.5f, 1.0f), 0.01f));

	RampEditorData.bDisableAllAdjustments = true;
	NotifyPropertyChanged(*RampAtlas, GET_MEMBER_NAME_CHECKED(FCurveAtlasEditorData, bDisableAllAdjustments));
	CHECK(TexelColor(*RampAtlas, 0, 0).Equals(FLinearColor::Black, 0.01f));
	CHECK(TexelColor(*RampAtlas, 0, 1).Equals(FLinearColor(1.0f / 3.0f, 1.0f / 3.0f, 1.0f / 3.0f, 1.0f), 0.01f));
	CHECK(TexelColor(*RampAtlas, 0, 3).Equals(FLinearColor::White, 0.01f));
}

} // namespace UE::Cook::Tests

#endif // WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION
