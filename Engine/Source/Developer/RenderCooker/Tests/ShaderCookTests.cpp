// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// Cooks of a project with no packages: what is cooked is the global shaders of the process.

#if WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION

#include "Cooker/CookDirector.h"
#include "Cooker/DefaultCookHost.h"
#include "Cooker/IShaderRecompileRequest.h"
#include "DerivedDataCache.h"
#include "GlobalShaderMapCompiling.h"
#include "HAL/FileManager.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "RHIStrings.h"
#include "RenderCooker/IShaderCookHost.h"
#include "RenderCooker/ShaderLibraryCooker.h"
#include "RenderCooker/ShaderLibraryCooking.h"
#include "RenderCookerTestShaders.h"
#include "ShaderCodeLibrary.h"
#include "ShaderCompileJobManager.h"
#include "Templates/UnrealTemplate.h"
#include "TestHarness.h"

namespace UE::Cook::Tests
{

// One cook by the book of no packages into a directory of its own.
struct FTestCook
{
	explicit FTestCook(ECookByTheBookOptions ExtraOptions = ECookByTheBookOptions::None, const FString& InOutputDir = MakeTestOutputDirectory())
		: OutputDir(InOutputDir)
	{
		Cooker.Initialize(ECookMode::CookByTheBook, ECookInitializationFlags::None, OutputDir);
		FCookDirector::FCookByTheBookStartupOptions Options;
		Options.TargetPlatforms.Add(GetTestTargetPlatform());
		Options.CookOptions = ExtraOptions | ECookByTheBookOptions::NoGameAlwaysCookPackages | ECookByTheBookOptions::NoAlwaysCookMaps
			| ECookByTheBookOptions::NoDefaultMaps | ECookByTheBookOptions::NoStartupPackages | ECookByTheBookOptions::NoInputPackages;
		InitializeCookGlobals();
		Cooker.StartCookByTheBook(Options);
	}

	~FTestCook()
	{
		Finish();
		IFileManager::Get().DeleteDirectory(*OutputDir, false, true);
	}

	void Finish()
	{
		while (Cooker.IsCookByTheBookRunning())
		{
			Cooker.TickCookByTheBook(1.f);
		}
	}

	// The libraries are in Content, and the cook keeps a copy of them in its metadata.
	TArray<FString> FindFiles(const TCHAR* Wildcard, const TCHAR* Directory = TEXT("Content")) const
	{
		TArray<FString> Files;
		IFileManager::Get().FindFilesRecursive(Files, *(OutputDir / Directory), Wildcard, true, false);
		Files.Sort();
		return Files;
	}

	const FString OutputDir;
	FDefaultCookHost Host;
	FCookDirector Cooker{ Host };
};

TEST_CASE("RenderCooker::ShaderCook::WritesGlobalShaders", "[RenderCooker]")
{
	FTestCook Cook;
	Cook.Finish();
	CHECK(!Cook.Cooker.IsInSession());

	for (FName Format : GetTestShaderFormats())
	{
		INFO(TCHAR_TO_UTF8(*Format.ToString()));
		CHECK(IFileManager::Get().FileSize(*(Cook.OutputDir / "Engine" / FString::Printf(TEXT("GlobalShaderCache-%s.bin"), *Format.ToString()))) > 0);
		CHECK(Cook.FindFiles(*FString::Printf(TEXT("ShaderArchive-Global-%s-*.ushaderbytecode"), *Format.ToString())).Num() == 1);
		CHECK(Cook.FindFiles(*FString::Printf(TEXT("ShaderAssetInfo-Global-%s-*.assetinfo.json"), *Format.ToString())).Num() == 1);
		CHECK(Cook.FindFiles(*FString::Printf(TEXT("ShaderTypeInfo-Global-%s-*.stinfo"), *Format.ToString())).Num() == 1);

		// The stats have a row per shader type with the number of shaders it has in the library.
		const TArray<FString> Stats = Cook.FindFiles(*FString::Printf(TEXT("ShaderTypeStats-%s.csv"), *Format.ToString()), TEXT(""));
		REQUIRE(Stats.Num() == 1);
		FString Rows;
		REQUIRE(FFileHelper::LoadFileToString(Rows, *Stats[0]));
		CHECK(Rows.Contains(FString::Printf(TEXT("\"FRenderCookerTestVS\",\"Global\",\"SF_Vertex\",\"%d\","), GNumTestPermutations)));
		CHECK(Rows.Contains(FString::Printf(TEXT("\"FRenderCookerTestPS\",\"Global\",\"SF_Pixel\",\"%d\","), GNumTestPermutations - 1)));
	}
}

TEST_CASE("RenderCooker::ShaderCook::ShaderCookerOfTheServer", "[RenderCooker]")
{
	FTestCook Cook;
	FShaderCooker& ShaderCooker = FShaderCooker::Get(Cook.Cooker);
	CHECK(&ShaderCooker.Cooker == &Cook.Cooker);
	CHECK(ShaderCooker.IsUsingShaderCodeLibrary());
	CHECK(!ShaderCooker.IsMaterialShaderCompilationDisabled());
	CHECK(!ShaderCooker.IsUsingZenShaderOutput());
	CHECK(ShaderCooker.GetProjectShaderLibraryName() == TEXT("RenderCookerTests"));

	FString ShaderCodeDir;
	FString MetaDataPath;
	ShaderCooker.GetShaderLibraryPaths(GetTestTargetPlatform(), ShaderCodeDir, MetaDataPath);
	ShaderCodeDir = FPaths::ConvertRelativePathToFull(ShaderCodeDir);
	MetaDataPath = FPaths::ConvertRelativePathToFull(MetaDataPath);
	CHECK(FPaths::IsUnderDirectory(ShaderCodeDir, Cook.OutputDir));
	CHECK(FPaths::IsUnderDirectory(MetaDataPath, Cook.OutputDir));
	CHECK(MetaDataPath.EndsWith(TEXT("PipelineCaches")));

	Cook.Finish();
	CHECK(!ShaderCooker.HasAsyncWork());
	CHECK(ShaderCooker.GetNumRemainingAsyncJobs() == 0);

	// The libraries are written where the shader cooker says.
	TArray<FString> Libraries;
	IFileManager::Get().FindFiles(Libraries, *(ShaderCodeDir / "ShaderArchive-Global-*.ushaderbytecode"), true, false);
	CHECK(Libraries.Num() == GetTestShaderFormats().Num());
}

TEST_CASE("RenderCooker::ShaderCook::ZenShaderTargetsHaveShaderFormats", "[RenderCooker]")
{
	FTestCook Cook;
	FShaderCooker& ShaderCooker = FShaderCooker::Get(Cook.Cooker);
	const ITargetPlatform* Server = GetTargetPlatformManagerRef().FindTargetPlatform(TEXT("WindowsServer"));
	REQUIRE(Server);
	REQUIRE(!GetTestShaderFormats().IsEmpty());

	CHECK(!ShaderCooker.IsZenShaderTarget(GetTestTargetPlatform()));
	{
		TGuardValue<bool> ZenShaderOutput(ShaderCooker.bZenChunksShaderOutput, true);
		CHECK(ShaderCooker.IsZenShaderTarget(GetTestTargetPlatform()));
		CHECK(!ShaderCooker.IsZenShaderTarget(Server));
	}
	Cook.Finish();
}

TEST_CASE("RenderCooker::ShaderCook::NoMaterialShaderCompile", "[RenderCooker]")
{
	FTestCook Cook(ECookByTheBookOptions::NoMaterialShaderCompile);
	CHECK(FShaderCooker::Get(Cook.Cooker).IsMaterialShaderCompilationDisabled());
	Cook.Finish();
	// The global shaders are not material shaders.
	CHECK(Cook.FindFiles(TEXT("ShaderArchive-Global-*.ushaderbytecode")).Num() == GetTestShaderFormats().Num());
}

TEST_CASE("RenderCooker::ShaderCook::CooksAreDeterministic", "[RenderCooker]")
{
	FTestCook First;
	First.Finish();
	FTestCook Second;
	Second.Finish();

	const TArray<FString> FirstLibraries = First.FindFiles(TEXT("ShaderArchive-Global-*.ushaderbytecode"));
	const TArray<FString> SecondLibraries = Second.FindFiles(TEXT("ShaderArchive-Global-*.ushaderbytecode"));
	REQUIRE(!FirstLibraries.IsEmpty());
	REQUIRE(FirstLibraries.Num() == SecondLibraries.Num());
	for (int32 Index = 0; Index < FirstLibraries.Num(); ++Index)
	{
		INFO(TCHAR_TO_UTF8(*FirstLibraries[Index]));
		TArray<uint8> FirstBytes;
		TArray<uint8> SecondBytes;
		REQUIRE(FFileHelper::LoadFileToArray(FirstBytes, *FirstLibraries[Index]));
		REQUIRE(FFileHelper::LoadFileToArray(SecondBytes, *SecondLibraries[Index]));
		CHECK(FPaths::GetCleanFilename(FirstLibraries[Index]) == FPaths::GetCleanFilename(SecondLibraries[Index]));
		CHECK(FirstBytes == SecondBytes);
	}
}

// Forwards to the host of the process and records what the cook asks of it.
class FRecordingShaderCookHost final : public IShaderCookHost
{
public:
	FRecordingShaderCookHost() { SetShaderCookHost(*this); }
	virtual ~FRecordingShaderCookHost() override { SetShaderCookHost(Inner); }

	virtual void SkipShaderCompilation(bool bSkip) override
	{
		SkippedShaderCompilation.Add(bSkip);
		Inner.SkipShaderCompilation(bSkip);
	}
	virtual void SetAllowForIncompleteShaderMaps(bool bAllow) override { Inner.SetAllowForIncompleteShaderMaps(bAllow); }
	virtual void WriteShaderStats() override { Inner.WriteShaderStats(); }
	virtual void RecompileGlobalShaders(const FString& PlatformName, bool bChangedOnly, const FString& OutputDirectory) override
	{
		RecompiledPlatforms.Add(PlatformName);
		RecompileOutputDirectories.Add(OutputDirectory);
		Inner.RecompileGlobalShaders(PlatformName, bChangedOnly, OutputDirectory);
	}
	virtual TUniquePtr<IShaderRecompileRequest> ReadShaderRecompileRequest(const FString& PlatformName, FArchive& Ar) override { return Inner.ReadShaderRecompileRequest(PlatformName, Ar); }
	virtual bool RecompileChangedShaders(const FString& PlatformName) override { return Inner.RecompileChangedShaders(PlatformName); }
	virtual int32 RunShaderPipelineCacheTools(const FString& Args) override { return Inner.RunShaderPipelineCacheTools(Args); }
	virtual IMPCollector* CreateShaderStatsCollector(bool bCoordinator) override { return Inner.CreateShaderStatsCollector(bCoordinator); }
	virtual void ShutdownShaderCompilers(TConstArrayView<const ITargetPlatform*> TargetPlatforms, TConstArrayView<FString> MetadataDirectories) override
	{
		ShutdownPlatforms.Append(TargetPlatforms);
		ShutdownMetadataDirectories.Append(MetadataDirectories);
		Inner.ShutdownShaderCompilers(TargetPlatforms, MetadataDirectories);
	}

	IShaderCookHost& Inner = GetShaderCookHost();
	TArray<bool> SkippedShaderCompilation;
	TArray<FString> RecompiledPlatforms;
	TArray<FString> RecompileOutputDirectories;
	TArray<const ITargetPlatform*> ShutdownPlatforms;
	TArray<FString> ShutdownMetadataDirectories;
};

TEST_CASE("RenderCooker::ShaderCook::AsksTheShaderCookHost", "[RenderCooker]")
{
	FRecordingShaderCookHost ShaderHost;
	{
		FTestCook Cook;
		Cook.Finish();

		REQUIRE(ShaderHost.RecompiledPlatforms.Num() == 1);
		CHECK(ShaderHost.RecompiledPlatforms[0] == TEXT("Windows"));
		CHECK(FPaths::IsSamePath(ShaderHost.RecompileOutputDirectories[0], Cook.OutputDir / ""));

		REQUIRE(ShaderHost.ShutdownPlatforms.Num() == 1);
		CHECK(ShaderHost.ShutdownPlatforms[0] == GetTestTargetPlatform());
		REQUIRE(ShaderHost.ShutdownMetadataDirectories.Num() == 1);
		CHECK(FPaths::IsUnderDirectory(FPaths::ConvertRelativePathToFull(ShaderHost.ShutdownMetadataDirectories[0]), Cook.OutputDir));
	}
}

TEST_CASE("RenderCooker::ShaderCook::RestoresShaderCompilation", "[RenderCooker]")
{
	FRecordingShaderCookHost ShaderHost;
	SECTION("A cook that compiles material shaders")
	{
		FTestCook().Finish();
		CHECK(ShaderHost.SkippedShaderCompilation == TArray<bool>{ false });
	}
	SECTION("A cook that does not")
	{
		FTestCook(ECookByTheBookOptions::NoMaterialShaderCompile).Finish();
		CHECK(ShaderHost.SkippedShaderCompilation == TArray<bool>{ true, false });
	}
	SECTION("A cancelled cook that does not")
	{
		FTestCook Cook(ECookByTheBookOptions::NoMaterialShaderCompile);
		Cook.Cooker.CancelCookByTheBook();
		CHECK(!Cook.Cooker.IsCookByTheBookRunning());
		CHECK(ShaderHost.SkippedShaderCompilation == TArray<bool>{ true, false });
	}
}

// Catches: a cancelled cook that leaves its shader library collection on, with a pointer into a cooker that is gone.
TEST_CASE("RenderCooker::ShaderCook::CooksAfterACancelledCook", "[RenderCooker]")
{
	{
		FTestCook Cancelled;
		CHECK(FShaderLibraryCooker::IsShaderLibraryEnabled());
		CHECK(FShaderCodeLibrary::IsEnabled());
		Cancelled.Cooker.CancelCookByTheBook();
		CHECK(!Cancelled.Cooker.IsCookByTheBookRunning());
		CHECK(!FShaderLibraryCooker::IsShaderLibraryEnabled());
		CHECK(!FShaderCodeLibrary::IsEnabled());
	}
	FTestCook Cook;
	Cook.Finish();
	CHECK(Cook.FindFiles(TEXT("ShaderArchive-Global-*.ushaderbytecode")).Num() == GetTestShaderFormats().Num());
}

TEST_CASE("RenderCooker::ShaderCook::CooksAgainIntoTheSameDirectory", "[RenderCooker]")
{
	FTestCook First;
	First.Finish();
	const TArray<FString> FirstLibraries = First.FindFiles(TEXT("ShaderArchive-Global-*.ushaderbytecode"));
	REQUIRE(FirstLibraries.Num() == GetTestShaderFormats().Num());
	TArray<TArray<uint8>> FirstBytes;
	for (const FString& Library : FirstLibraries)
	{
		REQUIRE(FFileHelper::LoadFileToArray(FirstBytes.AddDefaulted_GetRef(), *Library));
	}

	FTestCook Second(ECookByTheBookOptions::None, First.OutputDir);
	Second.Finish();

	// The second cook leaves one library per format, the same as the first: nothing stale, nothing twice.
	const TArray<FString> SecondLibraries = Second.FindFiles(TEXT("ShaderArchive-Global-*.ushaderbytecode"));
	REQUIRE(SecondLibraries == FirstLibraries);
	for (int32 Index = 0; Index < SecondLibraries.Num(); ++Index)
	{
		INFO(TCHAR_TO_UTF8(*SecondLibraries[Index]));
		TArray<uint8> SecondBytes;
		REQUIRE(FFileHelper::LoadFileToArray(SecondBytes, *SecondLibraries[Index]));
		CHECK(SecondBytes == FirstBytes[Index]);
	}
	CHECK(Second.FindFiles(TEXT("ShaderTypeInfo-Global-*.stinfo")).Num() == GetTestShaderFormats().Num());
}

TEST_CASE("RenderCooker::ShaderCook::EachServerHasItsOwnShaderCooker", "[RenderCooker]")
{
	FDefaultCookHost Host;
	FCookDirector First(Host);
	FCookDirector Second(Host);
	First.Initialize(ECookMode::CookByTheBook, ECookInitializationFlags::None, MakeTestOutputDirectory());
	Second.Initialize(ECookMode::CookByTheBook, ECookInitializationFlags::None, MakeTestOutputDirectory());
	CHECK(&FShaderCooker::Get(First) != &FShaderCooker::Get(Second));
	CHECK(&FShaderCooker::Get(First).Cooker == &First);
	CHECK(&FShaderCooker::Get(Second).Cooker == &Second);
}

#if WITH_EDITOR
TEST_CASE("RenderCooker::ShaderCook::ReleasesResultsNoMaterialWaitsFor", "[RenderCooker]")
{
	// The cook's manager releases the jobs of a shader map id that no material is compiling, as it does the global
	// shader map's.
	REQUIRE(GShaderCompileJobManager);
	// The derived data cache asserts unless it is created on the game thread; submitting jobs can first reach it on a worker thread.
	UE::DerivedData::GetCache();
	REQUIRE(GetTestTargetPlatform());
	const TArray<FName> Formats = GetTestShaderFormats();
	REQUIRE(!Formats.IsEmpty());
	const EShaderPlatform Platform = ShaderFormatToLegacyShaderPlatform(Formats[0]);

	// Compiled global shaders go into the platform's global shader map, which the cook creates first.
	CompileGlobalShaderMap(Platform, GetTestTargetPlatform(), false);
	GShaderCompileJobManager->FinishCompilation(nullptr, { GlobalShaderMapId });

	TArray<FShaderCommonCompileJobPtr> Jobs;
	FGlobalShaderTypeCompiler::BeginCompileShader(&FRenderCookerTestVS::GetStaticType(), 0, Platform, EShaderPermutationFlags::None, Jobs);
	REQUIRE(Jobs.Num() == 1);
	const FShaderCompileJob* GlobalJob = Jobs[0]->GetSingleShaderJob();
	REQUIRE(GlobalJob);

	// The copy has the global job's input, so the job cache may answer it with the global job's output.
	const int32 UnknownId = 0x7FFF0001;
	REQUIRE(!GShaderCompileJobManager->IsCompilingShaderMap(UnknownId));
	FShaderCompileJob* UnknownJob = GShaderCompileJobManager->PrepareShaderCompileJob(UnknownId, GlobalJob->Key, EShaderCompileJobPriority::Normal);
	REQUIRE(UnknownJob);
	UnknownJob->Input = GlobalJob->Input;
	Jobs.Add(FShaderCommonCompileJobPtr(UnknownJob));

	GShaderCompileJobManager->SubmitJobs(Jobs, FString());
	GShaderCompileJobManager->FinishCompilation(TEXT("ReleasesResultsNoMaterialWaitsFor"), { GlobalShaderMapId, UnknownId });

	CHECK((Jobs[0]->GetStatus() == EShaderCompileJobStatus::Released));
	CHECK((Jobs[1]->GetStatus() == EShaderCompileJobStatus::Released));
}
#endif // WITH_EDITOR

} // namespace UE::Cook::Tests

#endif // WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION
