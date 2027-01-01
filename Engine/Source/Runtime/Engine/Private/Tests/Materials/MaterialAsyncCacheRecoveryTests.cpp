// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Containers/ArrayView.h"
#include "Containers/Set.h"
#include "DerivedDataCache.h"
#include "Engine/Texture2D.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "IO/IoHash.h"
#include "MaterialAsyncCacheTracker.h"
#include "MaterialCacheAttemptValidation.h"
#include "MaterialDomain.h"
#include "Materials/MaterialBuildData.h"
#include "Materials/MaterialInstanceConstantBuildData.h"
#include "MaterialShared.h"
#include "Materials/Material.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialEngineData.h"
#include "Materials/MaterialExpressionCollectionParameter.h"
#include "Materials/MaterialExpressionFunctionOutput.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialExpressionScalarParameter.h"
#include "Materials/MaterialExpressionStaticSwitchParameter.h"
#include "Materials/MaterialExpressionTextureSample.h"
#include "Materials/MaterialFunction.h"
#include "Materials/MaterialFunctionBuildData.h"
#include "Materials/MaterialFunctionInstance.h"
#include "Materials/MaterialFunctionInstanceBuildData.h"
#include "Materials/MaterialInstance.h"
#include "Materials/MaterialInstanceBuildData.h"
#include "Materials/MaterialInstanceConstant.h"
#include "Materials/MaterialParameterCollection.h"
#include "Materials/MaterialParameters.h"
#include "Materials/MaterialShaderMapKey.h"
#include "Materials/MaterialSourceTemplate.h"
#include "Materials/MaterialUpdateContext.h"
#include "Materials/Translation/MaterialTranslator.h"
#include "Materials/Translation/MaterialTranslatorDDC.h"
#include "Misc/App.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "Misc/ScopeExit.h"
#include "Misc/StringBuilder.h"
#include "RenderUtils.h"
#include "RHIFeatureLevel.h"
#include "RHIShaderPlatform.h"
#include "Serialization/MemoryWriter.h"
#include "ShaderCompiler.h"
#include "ShaderCore.h"
#include "StaticParameterSet.h"
#include "UObject/ObjectSaveContext.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UnrealType.h"

// Defined in ObjectCacheContext.cpp, in this module. Called directly so the test exercises the iteration path whatever
// Editor.ObjectReverseLookupMode is, without changing that console variable.
namespace ObjectCacheContextImpl
{
	void GetMaterialsAffectedByMaterials_Iteration(TArrayView<UMaterialInterface*> InMaterials, TSet<UMaterialInterface*>& OutAffectedMaterials);
}

DEFINE_LOG_CATEGORY_STATIC(LogMaterialAsyncCacheRecoveryTests, Log, All);

namespace MaterialAsyncCacheRecoveryTests
{
	/**
	 * Whether FMaterial::BeginCacheShaders can leave a cache of Material pending on its MIR translation lookup, mirroring the conditions
	 * of BeginPendingTranslationLookup and BeginMaterialTranslationAsyncLookup. Fills OutReason when it cannot.
	 */
	static bool CanLeaveCachePending(const UMaterial& Material, FString& OutReason)
	{
		const IConsoleVariable* AsyncTranslationOnLoad = IConsoleManager::Get().FindConsoleVariable(TEXT("r.Material.AsyncTranslationOnLoad"));
		if (!GIsEditor || IsRunningCommandlet())
		{
			OutReason = TEXT("pending shader caches only exist in an editor that is not running a commandlet");
		}
		else if (!FApp::CanEverRender())
		{
			OutReason = TEXT("this process cannot render");
		}
		else if (!GShaderCompilingManager || GShaderCompilingManager->IsShaderCompilationSkipped())
		{
			OutReason = TEXT("shader compilation is skipped");
		}
		else if (IsMaterialMapDDCEnabled())
		{
			OutReason = TEXT("material maps are loaded from the DDC, so caches wait on that load instead of a translation lookup");
		}
		else if (!AsyncTranslationOnLoad || !AsyncTranslationOnLoad->GetBool())
		{
			OutReason = TEXT("r.Material.AsyncTranslationOnLoad is disabled");
		}
		else if (FParse::Param(FCommandLine::Get(), TEXT("nomaterialtranslationddc")) || !FPlatformProcess::SupportsMultithreading())
		{
			OutReason = TEXT("MIR translations are not read from the DDC");
		}
		else if (!Material.IsUsingNewHLSLGenerator())
		{
			OutReason = TEXT("r.Material.Translator.EnableNew is 0, so materials do not use the MIR translator");
		}
		return OutReason.IsEmpty();
	}

	/** A transient material that uses the MIR translator, in a domain with few shaders. Its fresh state id keeps any shader map from being found in memory. */
	static UMaterial* CreateMirMaterial()
	{
		UMaterial* Material = NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient);
		Material->MaterialDomain = MD_PostProcess;
		Material->bMaterialTranslatorProfileOverridden = true;
		Material->MaterialTranslatorProfile = EMaterialTranslatorProfile::Standard;
		return Material;
	}

	/** As UMaterial::PostLoad does when shaders are compiled on demand: begins caches that can stay pending on their translation lookup. */
	static void BeginPendingCache(UMaterial& Material)
	{
		FMaterialAsyncCacheTracker::FAllowPendingScope AllowPending;
		Material.ForceRecompileForRendering(EMaterialShaderPrecompileMode::None);
	}

	/** The resources are created for the shader platforms of the cached feature levels, which need not include GMaxRHIShaderPlatform. */
	static EShaderPlatform GetCachedShaderPlatform()
	{
		return GShaderPlatformForFeatureLevel[GetRuntimeSwitchedFeatureLevel()];
	}

	/** Key construction reads uniform expressions, which would finish a pending resource. Inspect these fixtures through an untracked probe. */
	static FMaterialShaderMapId BuildCurrentShaderMapId(const FMaterialResource& Resource, FIoHash* OutTranslationKey = nullptr)
	{
		UMaterialInterface* Interface = Resource.GetMaterialInterface();
		FMaterialResource Probe;
		Probe.SetMaterial(Interface->GetMaterial(), Cast<UMaterialInstance>(Interface), Resource.GetShaderPlatform(), Resource.GetQualityLevel());
		FMaterialShaderMapId ShaderMapId;
		Probe.BuildShaderMapId(ShaderMapId, nullptr);
		if (OutTranslationKey)
		{
			*OutTranslationKey = MaterialTranslation::FindOrComputeMIRTranslationDDCKeyHash(Probe, ShaderMapId);
		}
		return ShaderMapId;
	}

	/** The key the resource's current inputs give for ShaderMapId, computed through an untracked probe so no tracked lookup can be reused. */
	static FIoHash ComputeUntrackedTranslationKey(const FMaterialResource& Resource, const FMaterialShaderMapId& ShaderMapId)
	{
		UMaterialInterface* Interface = Resource.GetMaterialInterface();
		FMaterialResource Probe;
		Probe.SetMaterial(Interface->GetMaterial(), Cast<UMaterialInstance>(Interface), Resource.GetShaderPlatform(), Resource.GetQualityLevel());
		return MaterialTranslation::FindOrComputeMIRTranslationDDCKeyHash(Probe, ShaderMapId);
	}

	/**
	 * Brings the tracker back to its baseline for Material whatever state a failed check left it in: caches its cancelled resources again,
	 * finishes the pending ones and updates its deferred derived data, then drops its compilation and publishes what was queued.
	 */
	static void CleanUpTrackedMaterial(UMaterial& Material)
	{
		FMaterialAsyncCacheTracker& Tracker = FMaterialAsyncCacheTracker::Get();
		Tracker.FinishPendingFor(Material);
		Material.CancelOutstandingCompilation();
		Tracker.ProcessReady();
		Material.MarkAsGarbage();
	}

	static UMaterialInstanceConstant* CreateInstance(UMaterialInterface* Parent)
	{
		UMaterialInstanceConstant* Instance = NewObject<UMaterialInstanceConstant>(GetTransientPackage(), NAME_None, RF_Transient);
		// Assigned directly: the iteration only walks Parent, and SetParentEditorOnly would also set up render proxies and the reverse lookup cache.
		Instance->Parent = Parent;
		return Instance;
	}

	template<typename ExpressionType>
	static ExpressionType* AddExpression(UMaterial& Material)
	{
		ExpressionType* Expression = NewObject<ExpressionType>(&Material);
		Material.GetPartial<FMaterialBuildData>().GetExpressionCollection().AddExpression(Expression);
		Expression->Material = &Material;
		return Expression;
	}

	static const FName GraphSwitchName(TEXT("MaterialAsyncCacheGraphSwitch"));

	/**
	 * A MIR material whose emissive output is a static switch, both inputs of which read one of two scalar parameters. Swapping the
	 * parameter both inputs read changes the translation (the uniform parameters differ) without changing the shader map id: no
	 * connection, usage, function or static parameter changes, only the graph, which only the state id captures.
	 */
	struct FGraphSwapFixture
	{
		TStrongObjectPtr<UMaterial> Material;
		UMaterialExpressionScalarParameter* ParamA = nullptr;
		UMaterialExpressionScalarParameter* ParamB = nullptr;
		UMaterialExpressionStaticSwitchParameter* Switch = nullptr;

		/** Connects the switch to ParamB, through the same cancellation hook MaterialEditingLibrary calls before mutating a graph. */
		void SwapToB()
		{
			CancelPendingMaterialCachesForEdit(*Material);
			Switch->A.Connect(0, ParamB);
			Switch->B.Connect(0, ParamB);
		}
	};

	static FGraphSwapFixture CreateGraphSwapFixture()
	{
		FGraphSwapFixture Fixture;
		Fixture.Material.Reset(CreateMirMaterial());
		UMaterial& Material = *Fixture.Material;

		Fixture.ParamA = AddExpression<UMaterialExpressionScalarParameter>(Material);
		Fixture.ParamA->ParameterName = TEXT("MaterialAsyncCacheGraphA");
		Fixture.ParamA->DefaultValue = 0.25f;
		Fixture.ParamA->UpdateParameterGuid(true, false);

		Fixture.ParamB = AddExpression<UMaterialExpressionScalarParameter>(Material);
		Fixture.ParamB->ParameterName = TEXT("MaterialAsyncCacheGraphB");
		Fixture.ParamB->DefaultValue = 0.75f;
		Fixture.ParamB->UpdateParameterGuid(true, false);

		Fixture.Switch = AddExpression<UMaterialExpressionStaticSwitchParameter>(Material);
		Fixture.Switch->ParameterName = GraphSwitchName;
		Fixture.Switch->UpdateParameterGuid(true, false);
		Fixture.Switch->A.Connect(0, Fixture.ParamA);
		Fixture.Switch->B.Connect(0, Fixture.ParamA);

		Material.GetEditorOnlyData()->EmissiveColor.Connect(0, Fixture.Switch);
		Material.UpdateCachedExpressionData();
		return Fixture;
	}

	/**
	 * Translates the current graph of Material (with Instance's static parameters when not null) for Platform and QualityLevel without
	 * the translation DDC, the expected content of a shader map cached now under ShaderMapId. OutEnvironment, when not null, receives
	 * the translation's compiler environment, which holds the generated Material.ush.
	 */
	static bool TranslateReference(FAutomationTestBase& Test, UMaterial& Material, UMaterialInstance* Instance, EShaderPlatform Platform,
		EMaterialQualityLevel::Type QualityLevel, const FMaterialShaderMapId& ShaderMapId, FMaterialCompilationOutput& OutCompilationOutput,
		TRefCountPtr<FSharedShaderCompilerEnvironment>* OutEnvironment = nullptr)
	{
		FMaterialResource Resource;
		Resource.SetMaterial(&Material, Instance, Platform, QualityLevel);
		FStaticParameterSet StaticParameters;
		Resource.GetStaticParameterSet(StaticParameters);

		TArray<FString> CompileErrors;
		FTranslateMaterialParams Params;
		Params.Material = &Resource;
		Params.FeatureLevel = GetMaxSupportedFeatureLevel(Platform);
		Params.QualityLevel = QualityLevel;
		Params.StaticParameters = &StaticParameters;
		Params.ShaderMapId = &ShaderMapId;
		Params.OutCompileErrors = &CompileErrors;
		Params.bForceDisableTranslationDDC = true;

		TRefCountPtr<FSharedShaderCompilerEnvironment> Environment;
		if (MaterialTranslation::TranslateMaterialToHLSL(Params, OutCompilationOutput, Environment) != MaterialTranslation::EMaterialTranslationResult::Succeeded)
		{
			for (const FString& Error : CompileErrors)
			{
				Test.AddError(Error);
			}
			Test.AddError(TEXT("The reference translation failed."));
			return false;
		}
		if (OutEnvironment)
		{
			*OutEnvironment = Environment;
		}
		return true;
	}

	template <typename ElementType>
	static bool HaveSameElements(TConstArrayView<ElementType> A, TConstArrayView<ElementType> B)
	{
		if (A.Num() != B.Num())
		{
			return false;
		}
		for (int32 Index = 0; Index < A.Num(); ++Index)
		{
			if (A[Index] != B[Index])
			{
				return false;
			}
		}
		return true;
	}

	/**
	 * Whether two translations have the same uniforms. A MIR translation holds them in its uniform table and leaves its uniform
	 * expression set empty, so comparing the sets alone finds any two MIR translations equal.
	 */
	static bool HaveSameUniforms(const FMaterialCompilationOutput& A, const FMaterialCompilationOutput& B)
	{
		if (A.bUsesUniformTable != B.bUsesUniformTable || !(A.UniformExpressionSet == B.UniformExpressionSet))
		{
			return false;
		}

		const FMaterialUniformView UniformsA(A);
		const FMaterialUniformView UniformsB(B);
		for (uint32 TypeIndex = 0; TypeIndex < NumMaterialTextureParameterTypes; ++TypeIndex)
		{
			const EMaterialTextureParameterType Type = (EMaterialTextureParameterType)TypeIndex;
			if (!HaveSameElements(UniformsA.GetTextureParameters(Type), UniformsB.GetTextureParameters(Type)))
			{
				return false;
			}
		}
		return HaveSameElements(UniformsA.GetNumericParameters(), UniformsB.GetNumericParameters())
			&& HaveSameElements(UniformsA.GetTextureCollectionParameters(), UniformsB.GetTextureCollectionParameters())
			&& HaveSameElements(UniformsA.GetExternalTextureParameters(), UniformsB.GetExternalTextureParameters())
			&& HaveSameElements(UniformsA.GetVTStacks(), UniformsB.GetVTStacks())
			&& HaveSameElements(UniformsA.GetMaterialCacheTagStacks(), UniformsB.GetMaterialCacheTagStacks())
			&& HaveSameElements(UniformsA.GetMaterialCacheFieldStacks(), UniformsB.GetMaterialCacheFieldStacks())
			&& HaveSameElements(UniformsA.GetParameterCollections(), UniformsB.GetParameterCollections())
			&& UniformsA.GetNumPreshaders() == UniformsB.GetNumPreshaders()
			&& !(A.UniformTable.PreshaderData != B.UniformTable.PreshaderData);
	}

	/** A MIR translation as stored in the translation DDC. */
	struct FStoredTranslation
	{
		FMaterialCompilationOutput CompilationOutput;
		TMap<FString, FString> ShaderStringParameters;
		FShaderCompilerEnvironment Environment;
	};

	/** Reads the translation stored under KeyHash with a blocking request. Resource must not be pending, so no lookup of it is taken. */
	static bool ReadTranslationFromDDC(const FIoHash& KeyHash, const FMaterial& Resource, FStoredTranslation& Out)
	{
		bool bPrefetched = false;
		double DeserializeSeconds = 0.0;
		return MaterialTranslation::GetMIRTranslationFromDDC(KeyHash, Resource, nullptr, Out.CompilationOutput, Out.ShaderStringParameters, Out.Environment,
			bPrefetched, DeserializeSeconds);
	}

	/** Puts to the DDC are not waited for, so polls the key for up to TimeoutSeconds. */
	static bool WaitForTranslationInDDC(const FIoHash& KeyHash, const FMaterial& Resource, FStoredTranslation& Out, double TimeoutSeconds = 30.0)
	{
		const double EndTime = FPlatformTime::Seconds() + TimeoutSeconds;
		for (;;)
		{
			if (ReadTranslationFromDDC(KeyHash, Resource, Out))
			{
				return true;
			}
			if (FPlatformTime::Seconds() > EndTime)
			{
				return false;
			}
			FPlatformProcess::Sleep(0.05f);
		}
	}

	static const TCHAR* const GeneratedMaterialPath = TEXT("/Engine/Generated/Material.ush");

	/** The generated Material.ush of a translation, and the serialized rest of its compiler environment. */
	struct FTranslationCode
	{
		FString MaterialCode;
		TArray<uint8> EnvironmentBytes;
	};

	/** The code of a reference translation. Its environment holds Material.ush, which the translation DDC does not store, so it is split off. */
	static FTranslationCode GetReferenceCode(const FShaderCompilerEnvironment& Environment)
	{
		FTranslationCode Code;
		FShaderCompilerEnvironment Copy(Environment);
		if (const FString* MaterialCode = Copy.IncludeVirtualPathToContentsMap.Find(GeneratedMaterialPath))
		{
			Code.MaterialCode = *MaterialCode;
		}
		Copy.IncludeVirtualPathToContentsMap.Remove(GeneratedMaterialPath);
		FMemoryWriter Writer(Code.EnvironmentBytes);
		Writer << Copy;
		return Code;
	}

	/** The code of a stored translation: Material.ush resolved from its shader string parameters as a DDC hit does, and its environment. */
	static FTranslationCode GetStoredCode(const FStoredTranslation& Stored, EShaderPlatform Platform)
	{
		FTranslationCode Code;
		TMap<FString, FString> Parameters = Stored.ShaderStringParameters;
		int32 LineNumber = 0;
		FStringTemplateResolver Resolver = FMaterialSourceTemplate::Get().BeginResolve(Platform, &LineNumber);
		Parameters.Add(TEXT("line_number"), FString::Printf(TEXT("%u"), LineNumber));
		Resolver.SetParameterMap(&Parameters);
		Code.MaterialCode = Resolver.Finalize();
		FShaderCompilerEnvironment Copy(Stored.Environment);
		FMemoryWriter Writer(Code.EnvironmentBytes);
		Writer << Copy;
		return Code;
	}

	/**
	 * Non-fatally checks that a stored translation is the reference one: its uniform expressions, its generated Material.ush and the rest
	 * of its compiler environment. Returns whether all matched.
	 */
	static bool TestStoredTranslationMatches(FAutomationTestBase& Test, const FString& What, const FStoredTranslation& Stored, EShaderPlatform Platform,
		const FMaterialCompilationOutput& ReferenceOutput, const FShaderCompilerEnvironment& ReferenceEnvironment)
	{
		const FTranslationCode StoredCode = GetStoredCode(Stored, Platform);
		const FTranslationCode ReferenceCode = GetReferenceCode(ReferenceEnvironment);
		bool bMatches = Test.TestTrue(What + TEXT(": uniform expressions"), HaveSameUniforms(Stored.CompilationOutput, ReferenceOutput));
		bMatches &= Test.TestFalse(What + TEXT(": the reference has generated code"), ReferenceCode.MaterialCode.IsEmpty());
		bMatches &= Test.TestTrue(What + TEXT(": generated Material.ush"), StoredCode.MaterialCode == ReferenceCode.MaterialCode);
		bMatches &= Test.TestTrue(What + TEXT(": compiler environment"), StoredCode.EnvironmentBytes == ReferenceCode.EnvironmentBytes);
		return bMatches;
	}

	/** Waits for the shader map of Resource to finish compiling and returns it. */
	static const FMaterialShaderMap* FinishShaderMap(FMaterialResource& Resource)
	{
		Resource.FinishCompilation();
		return Resource.GetGameThreadShaderMap();
	}

	static int32 CountGuid(TConstArrayView<FGuid> Guids, const FGuid& Guid)
	{
		int32 Count = 0;
		for (const FGuid& Each : Guids)
		{
			Count += Each == Guid ? 1 : 0;
		}
		return Count;
	}

	static FMaterialParameterMetadata MakeSwitchValue(const UMaterialExpressionStaticSwitchParameter& Switch, bool bValue)
	{
		FMaterialParameterMetadata Meta;
		Meta.Value = bValue;
		Meta.ExpressionGuid = Switch.ExpressionGUID;
		return Meta;
	}

	static const FName TextureSwitchName(TEXT("MaterialAsyncCacheTextureSwitch"));

	/** A MIR base material whose emissive output samples TextureTrue or TextureFalse depending on a static switch, false by default. */
	struct FTextureSwitchFixture
	{
		TStrongObjectPtr<UMaterial> Material;
		UMaterialExpressionStaticSwitchParameter* Switch = nullptr;
	};

	static FTextureSwitchFixture CreateTextureSwitchFixture(UTexture* TextureTrue, UTexture* TextureFalse)
	{
		FTextureSwitchFixture Fixture;
		Fixture.Material.Reset(CreateMirMaterial());
		UMaterial& Material = *Fixture.Material;

		UMaterialExpressionTextureSample* SampleTrue = AddExpression<UMaterialExpressionTextureSample>(Material);
		SampleTrue->Texture = TextureTrue;
		SampleTrue->AutoSetSampleType();
		UMaterialExpressionTextureSample* SampleFalse = AddExpression<UMaterialExpressionTextureSample>(Material);
		SampleFalse->Texture = TextureFalse;
		SampleFalse->AutoSetSampleType();

		Fixture.Switch = AddExpression<UMaterialExpressionStaticSwitchParameter>(Material);
		Fixture.Switch->ParameterName = TextureSwitchName;
		Fixture.Switch->UpdateParameterGuid(true, false);
		Fixture.Switch->A.Connect(0, SampleTrue);
		Fixture.Switch->B.Connect(0, SampleFalse);

		Material.GetEditorOnlyData()->EmissiveColor.Connect(0, Fixture.Switch);
		// Compiles the base synchronously, so only the instance below is ever pending.
		Material.PostEditChange();
		return Fixture;
	}

	/**
	 * The texture lighting guids the instance contributes to its lighting guid chain: the chain minus what its parent chain holds. Reads
	 * through GetLightingGuidChain, which finishes pending shader maps first, as Lightmass export does.
	 */
	static void GetInstanceOnlyTextureGuidCounts(const UMaterialInstance& Instance, const FGuid& GuidTrue, const FGuid& GuidFalse, int32& OutTrue, int32& OutFalse)
	{
		TArray<FGuid> InstanceChain;
		Instance.GetLightingGuidChain(true, InstanceChain);
		TArray<FGuid> ParentChain;
		if (Instance.Parent)
		{
			Instance.Parent->GetLightingGuidChain(true, ParentChain);
		}
		OutTrue = CountGuid(InstanceChain, GuidTrue) - CountGuid(ParentChain, GuidTrue);
		OutFalse = CountGuid(InstanceChain, GuidFalse) - CountGuid(ParentChain, GuidFalse);
	}

	/** Finishes and publishes the instance's tracked state, then releases it. */
	static void CleanUpTrackedInstance(UMaterialInstance& Instance)
	{
		FMaterialAsyncCacheTracker& Tracker = FMaterialAsyncCacheTracker::Get();
		Tracker.FinishPendingFor(Instance);
		Tracker.ProcessReady();
		Instance.MarkAsGarbage();
	}

	/**
	 * Finishes and publishes until none of Interfaces has unfinished tracked state (pending, cancelled, recaching or deferred derived data),
	 * at most MaxRounds times, and returns whether it got there. The fixture's own state is checked rather than the tracker's total, which
	 * unrelated work can change meanwhile.
	 */
	static bool DrainTracker(TConstArrayView<UMaterialInterface*> Interfaces, int32 MaxRounds = 4)
	{
		FMaterialAsyncCacheTracker& Tracker = FMaterialAsyncCacheTracker::Get();
		auto HasUnfinished = [&Tracker, Interfaces]()
		{
			return Interfaces.ContainsByPredicate([&Tracker](const UMaterialInterface* Interface)
			{
				return Interface && Tracker.FindUnfinishedState(*Interface) != nullptr;
			});
		};
		for (int32 Round = 0; Round < MaxRounds && HasUnfinished(); ++Round)
		{
			for (UMaterialInterface* Interface : Interfaces)
			{
				Tracker.FinishPendingFor(*Interface);
			}
			Tracker.ProcessReady();
		}
		// Publishes owners a getter finished, which FindUnfinishedState does not report.
		Tracker.ProcessReady();
		if (HasUnfinished())
		{
			UE_LOGF(LogMaterialAsyncCacheRecoveryTests, Display, "DrainTracker: fixture work remains after %d rounds (tracker total %d).",
				MaxRounds, Tracker.GetNumPending());
			return false;
		}
		return true;
	}
}

// A native PostEditChangeProperty without Modify or PreEditChange, of a property that does not recompile the material, must not drop a cache
// left pending after load. CancelOutstandingCompilation forgets it, so unless the edit cancels it through the tracker first, nothing caches the
// resource again and it stays without a shader map.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAsyncCacheNativePhysMaterialEditTest,
	"System.Engine.Materials.AsyncCacheRecovery.NativePhysMaterialEditRecachesPendingCache",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAsyncCacheNativePhysMaterialEditTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAsyncCacheRecoveryTests;
	// The tracked paths only run with the feature on: keep it on whatever the configured value.
	const TGuardConsoleVariable<bool> AsyncTranslationOnLoad(TEXT("r.Material.AsyncTranslationOnLoad"), true);

	TStrongObjectPtr<UMaterial> Material(CreateMirMaterial());
	FString SkipReason;
	if (!CanLeaveCachePending(*Material, SkipReason))
	{
		AddInfo(FString::Printf(TEXT("Skipped: %s."), *SkipReason));
		Material->MarkAsGarbage();
		return true;
	}

	FMaterialAsyncCacheTracker& Tracker = FMaterialAsyncCacheTracker::Get();
	ON_SCOPE_EXIT
	{
		Material->CancelOutstandingCompilation();
		// Publishes the owner the recache queued, as the next shader compiling manager tick would, so the outstanding count is back to its baseline.
		Tracker.ProcessReady();
		Material->MarkAsGarbage();
		Material.Reset();
	};

	const int32 NumOutstandingBefore = Tracker.GetNumPending();

	BeginPendingCache(*Material);

	const EShaderPlatform ShaderPlatform = GetCachedShaderPlatform();
	const FMaterialResource* Resource = Material->GetMaterialResource(ShaderPlatform);
	UTEST_NOT_NULL(TEXT("The material has a resource for the current feature level's shader platform"), Resource);
	UTEST_TRUE(TEXT("The resource is pending on its translation lookup"), Tracker.IsPending(*Resource));
	UTEST_NULL(TEXT("The pending resource has no shader map yet"), Resource->GetGameThreadShaderMap());

	// The graph identity the pending cache began with. The edit below may have changed the graph without renewing it, since a
	// PhysMaterial edit does not recompile, so caching again under it could store a translation of the new graph under the old key.
	const FGuid PendingStateId = Material->StateId;
	UTEST_TRUE(TEXT("The pending cache began with the material's current state id"),
		BuildCurrentShaderMapId(*Resource).BaseMaterialId == PendingStateId);

	FProperty* PhysMaterialProperty = FindFProperty<FProperty>(UMaterial::StaticClass(), GET_MEMBER_NAME_CHECKED(FMaterialEngineProperties, PhysMaterial));
	UTEST_NOT_NULL(TEXT("UMaterial has a PhysMaterial property"), PhysMaterialProperty);

	UTEST_TRUE(TEXT("Key inspection left the real resource pending before the edit"), Tracker.IsPending(*Resource));
	FPropertyChangedEvent PropertyChangedEvent(PhysMaterialProperty, EPropertyChangeType::ValueSet);
	Material->PostEditChangeProperty(PropertyChangedEvent);

	Resource = Material->GetMaterialResource(ShaderPlatform);
	UTEST_NOT_NULL(TEXT("The material still has a resource for the current feature level's shader platform"), Resource);
	UTEST_FALSE(TEXT("The edit did not leave the resource pending"), Tracker.IsPending(*Resource));
	UTEST_FALSE(TEXT("The replacement cache completion has run"), Resource->IsCachingShaders());
	UTEST_NOT_NULL(TEXT("The replacement resource has a shader map"), Resource->GetGameThreadShaderMap());
	UTEST_EQUAL(TEXT("The recached material is queued for publishing"), Tracker.GetNumPending(), NumOutstandingBefore + 1);
	UTEST_TRUE(TEXT("The edit end renewed the graph identity captured by the cancelled cache"), Material->StateId != PendingStateId);
	UTEST_TRUE(TEXT("The stored shader map uses the renewed graph identity"),
		Resource->GetGameThreadShaderMap()->GetShaderMapId().BaseMaterialId == Material->StateId);
	UTEST_TRUE(TEXT("The stored shader map does not use the cancelled identity"),
		Resource->GetGameThreadShaderMap()->GetShaderMapId().BaseMaterialId != PendingStateId);

	return true;
}

// Caching a base material directly (here ForceRecompileForRendering, without any PostEditChangeProperty) after an edit notification cancelled
// its pending cache must renew its state id before building a key: the edit can have changed the graph, which only the state id captures.
// The second variant also changes a shader map id field unrelated to the graph identity, which must not stand in for the renewal.
// Only edit notifications are sent and no graph is changed, so even the old key would hold a translation of the same source.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAsyncCacheDirectRecompileAfterCancelTest,
	"System.Engine.Materials.AsyncCacheRecovery.DirectRecompileAfterCancelRenewsBaseIdentity",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAsyncCacheDirectRecompileAfterCancelTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAsyncCacheRecoveryTests;
	// The tracked paths only run with the feature on: keep it on whatever the configured value.
	const TGuardConsoleVariable<bool> AsyncTranslationOnLoad(TEXT("r.Material.AsyncTranslationOnLoad"), true);

	FMaterialAsyncCacheTracker& Tracker = FMaterialAsyncCacheTracker::Get();

	auto RunVariant = [this, &Tracker](bool bChangeUnrelatedKeyField, bool bEditAfterIdentityChange) -> bool
	{
		const TCHAR* VariantName = bChangeUnrelatedKeyField ? TEXT("unrelated key field changed") : TEXT("no other key change");
		if (bEditAfterIdentityChange)
		{
			VariantName = TEXT("further source edit after identity renewal");
		}

		TStrongObjectPtr<UMaterial> Material(CreateMirMaterial());
		FString SkipReason;
		if (!CanLeaveCachePending(*Material, SkipReason))
		{
			AddInfo(FString::Printf(TEXT("Skipped (%s): %s."), VariantName, *SkipReason));
			Material->MarkAsGarbage();
			return true;
		}

		ON_SCOPE_EXIT
		{
			CleanUpTrackedMaterial(*Material);
			Material.Reset();
		};

		const int32 NumOutstandingBefore = Tracker.GetNumPending();

		BeginPendingCache(*Material);

		const EShaderPlatform ShaderPlatform = GetCachedShaderPlatform();
		const FMaterialResource* Resource = Material->GetMaterialResource(ShaderPlatform);
		UTEST_NOT_NULL(TEXT("The material has a resource for the current feature level's shader platform"), Resource);
		UTEST_TRUE(TEXT("The resource is pending on its translation lookup"), Tracker.IsPending(*Resource));

		const FGuid PendingStateId = Material->StateId;
		const FMaterialShaderMapId PendingShaderMapId = BuildCurrentShaderMapId(*Resource);
		UTEST_TRUE(TEXT("The pending cache began with the material's current state id"), PendingShaderMapId.BaseMaterialId == PendingStateId);

		// As a native edit that notifies the tracker but ends without a PostEditChangeProperty.
		UTEST_TRUE(TEXT("Key inspection left the real resource pending before the edit"), Tracker.IsPending(*Resource));
		Tracker.CancelForEdit(*Material);

		// Nothing may translate under the old key from here on: the cancelled resource no longer holds its lookup.
		UTEST_FALSE(TEXT("The edit notification cancelled the pending cache"), Tracker.IsPending(*Resource));
		UTEST_TRUE(TEXT("The cancellation did not renew the state id by itself"), Material->StateId == PendingStateId);
		UTEST_EQUAL(TEXT("The cancelled owner is counted until it caches again"), Tracker.GetNumPending(), NumOutstandingBefore + 1);

		if (bChangeUnrelatedKeyField)
		{
			// Part of the full shader map id but not of the graph identity, so the full key differs while the state id does not.
			Material->MaterialTranslatorProfile = EMaterialTranslatorProfile::Legacy;
			const FMaterialShaderMapId ChangedShaderMapId = BuildCurrentShaderMapId(*Resource);
			UTEST_TRUE(TEXT("The unrelated field changed the full shader map id"),
				ChangedShaderMapId.bUsingNewHLSLGenerator != PendingShaderMapId.bUsingNewHLSLGenerator);
			UTEST_TRUE(TEXT("The full shader map id still carries the captured graph identity"), ChangedShaderMapId.BaseMaterialId == PendingStateId);
		}

		if (bEditAfterIdentityChange)
		{
			// Model a base renewal by another owner while this cancellation record survives. A later edit must invalidate the new id too.
			Material->StateId = FGuid::NewGuid();
			Tracker.CancelForEdit(*Material);
		}
		const FGuid StateIdBeforeRecache = Material->StateId;
		Material->ForceRecompileForRendering(EMaterialShaderPrecompileMode::None);

		Resource = Material->GetMaterialResource(ShaderPlatform);
		UTEST_NOT_NULL(TEXT("The material still has a resource for the current feature level's shader platform"), Resource);
		UTEST_TRUE(TEXT("Caching directly renewed the identity invalidated by the latest source edit"), Material->StateId != StateIdBeforeRecache);
		UTEST_FALSE(TEXT("The direct cache did not leave the resource pending"), Tracker.IsPending(*Resource));
		UTEST_FALSE(TEXT("The direct cache completion has run"), Resource->IsCachingShaders());
		UTEST_NOT_NULL(TEXT("The direct cache produced a shader map"), Resource->GetGameThreadShaderMap());
		UTEST_TRUE(TEXT("The stored shader map uses the renewed graph identity"),
			Resource->GetGameThreadShaderMap()->GetShaderMapId().BaseMaterialId == Material->StateId);
		UTEST_TRUE(TEXT("The stored shader map does not use the invalidated identity"),
			Resource->GetGameThreadShaderMap()->GetShaderMapId().BaseMaterialId != StateIdBeforeRecache);
		UTEST_EQUAL(TEXT("The direct cache stopped counting the cancelled owner"), Tracker.GetNumPending(), NumOutstandingBefore);
		return true;
	};

	const bool bWithoutKeyChange = RunVariant(false, false);
	const bool bWithKeyChange = RunVariant(true, false);
	const bool bAfterIdentityChange = RunVariant(false, true);
	return bWithoutKeyChange && bWithKeyChange && bAfterIdentityChange;
}

// UMaterialInstance::UpdateStaticPermutation opens a FResourceCacheScope, then supersedes its pending caches before caching new ones. Getters
// re-entered in between (e.g. through UpdateCachedData) call FinishPendingFor, which must not update the deferred derived data (e.g. Lightmass
// texture GUIDs) while the owner has neither a pending nor a cancelled resource, only an old one being replaced. A nested scope must not unmark
// the outer one. Driven on a base material with the same tracker calls, as reaching that window through UpdateStaticPermutation itself needs
// a hook inside it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAsyncCacheResourceCacheScopeTest,
	"System.Engine.Materials.AsyncCacheRecovery.ResourceCacheScopeKeepsDeferredDerivedData",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAsyncCacheResourceCacheScopeTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAsyncCacheRecoveryTests;
	// The tracked paths only run with the feature on: keep it on whatever the configured value.
	const TGuardConsoleVariable<bool> AsyncTranslationOnLoad(TEXT("r.Material.AsyncTranslationOnLoad"), true);

	FMaterialAsyncCacheTracker& Tracker = FMaterialAsyncCacheTracker::Get();

	// The second variant also compiles the material for ES3_1, so a second feature level's resource is pending in the fixture and must be
	// cancelled too: finishing it would queue a publication and leave the replacement-only window unexercised.
	auto RunVariant = [this, &Tracker](bool bExtraFeatureLevel) -> bool
	{
		const TCHAR* VariantName = bExtraFeatureLevel ? TEXT("two feature levels") : TEXT("current feature level");

		TStrongObjectPtr<UMaterial> Material(CreateMirMaterial());
		FString SkipReason;
		if (!CanLeaveCachePending(*Material, SkipReason))
		{
			AddInfo(FString::Printf(TEXT("Skipped (%s): %s."), VariantName, *SkipReason));
			Material->MarkAsGarbage();
			return true;
		}

		// Declared before assertions and resource scopes, so failed fixture checks also clean up.
		ON_SCOPE_EXIT
		{
			CleanUpTrackedMaterial(*Material);
			Material.Reset();
		};

		const ERHIFeatureLevel::Type ExtraFeatureLevel = ERHIFeatureLevel::ES3_1;
		if (bExtraFeatureLevel)
		{
			// Per material, so no global state needs restoring.
			UTEST_TRUE(TEXT("The editor does not already run at the extra feature level"), GetRuntimeSwitchedFeatureLevel() != ExtraFeatureLevel);
			UTEST_TRUE(TEXT("The extra feature level has a shader platform"), GShaderPlatformForFeatureLevel[ExtraFeatureLevel] < SP_NumPlatforms);
			Material->SetFeatureLevelToCompile(ExtraFeatureLevel, true);
		}

		const int32 NumOutstandingBefore = Tracker.GetNumPending();

		BeginPendingCache(*Material);

		const EShaderPlatform ShaderPlatform = GetCachedShaderPlatform();
		FMaterialResource* Resource = Material->GetMaterialResource(ShaderPlatform);
		UTEST_NOT_NULL(TEXT("The material has a resource for the current feature level's shader platform"), Resource);
		UTEST_TRUE(TEXT("The resource is pending on its translation lookup"), Tracker.IsPending(*Resource));

		// The fixture only adds ExtraFeatureLevel to the globally required levels.
		const uint32 FeatureLevels = UMaterialInterface::GetFeatureLevelsToCompileForAllMaterials()
			| (bExtraFeatureLevel ? (1u << ExtraFeatureLevel) : 0u);
		if (bExtraFeatureLevel)
		{
			const FMaterialResource* ExtraResource = Material->GetMaterialResource(GShaderPlatformForFeatureLevel[ExtraFeatureLevel]);
			UTEST_NOT_NULL(TEXT("The material has a resource for the extra feature level"), ExtraResource);
			UTEST_TRUE(TEXT("The extra feature level's resource is a different resource"), ExtraResource != Resource);
			UTEST_TRUE(TEXT("The extra feature level's resource is pending too"), Tracker.IsPending(*ExtraResource));
		}

		// As UMaterial::PostLoad does while its shader map is pending.
		UTEST_TRUE(TEXT("The derived data is deferred while the resource is pending"), Tracker.DeferShaderMapDerivedData(*Material));
		UTEST_TRUE(TEXT("The derived data is reported deferred"), Tracker.IsDerivedDataDeferred(*Material));

		{
			FMaterialAsyncCacheTracker::FResourceCacheScope OuterScope(*Material);

			// Cancel every fixture resource, as CancelPendingStaticPermutationCaches does. Finishing another feature level here
			// would queue publication and would no longer exercise the replacement-only window.
			int32 NumCancelled = 0;
			for (int32 FeatureLevel = 0; FeatureLevel < ERHIFeatureLevel::Num; ++FeatureLevel)
			{
				if ((FeatureLevels & (1u << FeatureLevel)) != 0)
				{
					if (FMaterialResource* FeatureResource = Material->GetMaterialResource(GShaderPlatformForFeatureLevel[FeatureLevel]))
					{
						NumCancelled += Tracker.IsPending(*FeatureResource) ? 1 : 0;
						FeatureResource->CancelSupersededPendingCache();
					}
				}
			}
			UTEST_TRUE(TEXT("Every pending fixture resource was cancelled"), NumCancelled >= (bExtraFeatureLevel ? 2 : 1));
			UTEST_FALSE(TEXT("No fixture resource remains pending"), Tracker.HasPendingDependency(*Material));

			Tracker.FinishPendingFor(*Material);
			UTEST_TRUE(TEXT("A nested FinishPendingFor keeps the derived data deferred while the old resource is replaced"),
				Tracker.IsDerivedDataDeferred(*Material));

			{
				FMaterialAsyncCacheTracker::FResourceCacheScope NestedScope(*Material);
				Tracker.FinishPendingFor(*Material);
				UTEST_TRUE(TEXT("FinishPendingFor in a nested scope keeps the derived data deferred"), Tracker.IsDerivedDataDeferred(*Material));
			}

			Tracker.FinishPendingFor(*Material);
			UTEST_TRUE(TEXT("Ending the nested scope did not unmark the outer one"), Tracker.IsDerivedDataDeferred(*Material));

			// The replacement cache, not pending as no FAllowPendingScope is alive. No edit happened, so its key is the superseded one.
			Material->ForceRecompileForRendering(EMaterialShaderPrecompileMode::None);
			Resource = Material->GetMaterialResource(ShaderPlatform);
			UTEST_NOT_NULL(TEXT("The material still has a resource for the current feature level's shader platform"), Resource);
			UTEST_FALSE(TEXT("The replacement cache is not pending"), Tracker.IsPending(*Resource));
			UTEST_TRUE(TEXT("The replacement cache exists"), Resource->GetGameThreadShaderMap() != nullptr || Resource->IsCachingShaders());

			Tracker.FinishPendingFor(*Material);
			UTEST_TRUE(TEXT("The derived data stays deferred until the outer scope ends"), Tracker.IsDerivedDataDeferred(*Material));
		}

		Tracker.FinishPendingFor(*Material);
		UTEST_FALSE(TEXT("Once the outer scope ended, FinishPendingFor updated the deferred derived data"), Tracker.IsDerivedDataDeferred(*Material));
		UTEST_EQUAL(TEXT("Nothing is left outstanding for the material"), Tracker.GetNumPending(), NumOutstandingBefore);
		return true;
	};

	const bool bCurrentFeatureLevel = RunVariant(false);
	const bool bTwoFeatureLevels = RunVariant(true);
	return bCurrentFeatureLevel && bTwoFeatureLevels;
}

// FinishPendingFor and PreSave fail a check when an owner is not finished, so a cancel or recache path that loses track of a resource is
// reported instead of leaving stale shader maps or derived data. Each state FindUnfinishedState names must be detected, and none may remain
// once FinishPendingFor finished the owner, or that check would fire on correct code.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAsyncCacheUnfinishedStateTest,
	"System.Engine.Materials.AsyncCacheRecovery.UnfinishedStateDetection",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAsyncCacheUnfinishedStateTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAsyncCacheRecoveryTests;
	// The tracked paths only run with the feature on: keep it on whatever the configured value.
	const TGuardConsoleVariable<bool> AsyncTranslationOnLoad(TEXT("r.Material.AsyncTranslationOnLoad"), true);

	FMaterialAsyncCacheTracker& Tracker = FMaterialAsyncCacheTracker::Get();
	TStrongObjectPtr<UMaterial> Material(CreateMirMaterial());
	FString SkipReason;
	if (!CanLeaveCachePending(*Material, SkipReason))
	{
		AddInfo(FString::Printf(TEXT("Skipped: %s."), *SkipReason));
		Material->MarkAsGarbage();
		return true;
	}
	ON_SCOPE_EXIT
	{
		CleanUpTrackedMaterial(*Material);
		Material.Reset();
	};

	// Null Expected means finished; otherwise the reported state must mention it.
	auto ExpectState = [this, &Tracker, &Material](const TCHAR* When, const TCHAR* Expected) -> bool
	{
		const TCHAR* State = Tracker.FindUnfinishedState(*Material);
		const bool bMatches = Expected ? (State && FCString::Strstr(State, Expected)) : !State;
		if (!bMatches)
		{
			AddError(FString::Printf(TEXT("%s: expected %s, found '%s'."), When, Expected ? Expected : TEXT("finished"), State ? State : TEXT("finished")));
		}
		return bMatches;
	};

	const uint32 FeatureLevels = UMaterialInterface::GetFeatureLevelsToCompileForAllMaterials();
	auto CancelSupersededCaches = [&Material, FeatureLevels]()
	{
		for (int32 FeatureLevel = 0; FeatureLevel < ERHIFeatureLevel::Num; ++FeatureLevel)
		{
			if ((FeatureLevels & (1u << FeatureLevel)) != 0)
			{
				if (FMaterialResource* Resource = Material->GetMaterialResource(GShaderPlatformForFeatureLevel[FeatureLevel]))
				{
					Resource->CancelSupersededPendingCache();
				}
			}
		}
	};

	UTEST_TRUE(TEXT("A new material is finished"), ExpectState(TEXT("Before caching"), nullptr));

	// As UMaterial::PostLoad does: pending caches, with the derived data deferred until they are done.
	BeginPendingCache(*Material);
	FMaterialResource* Resource = Material->GetMaterialResource(GetCachedShaderPlatform());
	UTEST_NOT_NULL(TEXT("The material has a resource"), Resource);
	UTEST_TRUE(TEXT("The resource is pending on its translation lookup"), Tracker.IsPending(*Resource));
	UTEST_TRUE(TEXT("The derived data is deferred"), Tracker.DeferShaderMapDerivedData(*Material));
	UTEST_TRUE(TEXT("A pending cache is detected"), ExpectState(TEXT("While pending"), TEXT("pending")));

	// An edit cancels the cache; the owner caches again at the end of the edit, or when something needs it.
	CancelPendingMaterialCachesForEdit(*Material);
	UTEST_TRUE(TEXT("A cancelled cache is detected"), ExpectState(TEXT("After an edit cancelled the cache"), TEXT("cancelled")));
	Tracker.FinishPendingFor(*Material);
	UTEST_TRUE(TEXT("FinishPendingFor caches the cancelled owner again and updates its derived data"), ExpectState(TEXT("After FinishPendingFor"), nullptr));

	// A superseded cache leaves only the deferred derived data, which a replacement cache keeps deferred while it runs.
	// A fresh material, so the cache cannot find the shader map the recache above compiled and must be pending again.
	CleanUpTrackedMaterial(*Material);
	Material.Reset(CreateMirMaterial());
	BeginPendingCache(*Material);
	FMaterialResource* SupersededResource = Material->GetMaterialResource(GetCachedShaderPlatform());
	UTEST_TRUE(TEXT("The second resource is pending"), SupersededResource && Tracker.IsPending(*SupersededResource));
	UTEST_TRUE(TEXT("The derived data is deferred again"), Tracker.DeferShaderMapDerivedData(*Material));
	CancelSupersededCaches();
	UTEST_TRUE(TEXT("Deferred derived data is detected"), ExpectState(TEXT("After superseding the cache"), TEXT("deferred")));
	{
		FMaterialAsyncCacheTracker::FResourceCacheScope Scope(*Material);
		UTEST_TRUE(TEXT("A replacement cache is detected"), ExpectState(TEXT("During a replacement cache"), TEXT("recached")));
	}
	Tracker.FinishPendingFor(*Material);
	UTEST_TRUE(TEXT("FinishPendingFor updates the deferred derived data"), ExpectState(TEXT("After the replacement cache"), nullptr));
	return true;
}

// The translation of a pending cache reuses the MIR DDC key its lookup hashed while the shader map id, the shader parameters and the console
// variables are unchanged, and rebuilds it from a shader parameter changed without any hook.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAsyncCacheTranslationKeyReuseTest,
	"System.Engine.Materials.AsyncCacheRecovery.TranslationKeyReuse",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAsyncCacheTranslationKeyReuseTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAsyncCacheRecoveryTests;
	// The tracked paths only run with the feature on: keep it on whatever the configured value.
	const TGuardConsoleVariable<bool> AsyncTranslationOnLoad(TEXT("r.Material.AsyncTranslationOnLoad"), true);

	FMaterialAsyncCacheTracker& Tracker = FMaterialAsyncCacheTracker::Get();
	TStrongObjectPtr<UMaterial> Material(CreateMirMaterial());
	FString SkipReason;
	if (!CanLeaveCachePending(*Material, SkipReason))
	{
		AddInfo(FString::Printf(TEXT("Skipped: %s."), *SkipReason));
		Material->MarkAsGarbage();
		return true;
	}
	const EBlendMode OriginalBlendMode = Material->BlendMode;
	ON_SCOPE_EXIT
	{
		Material->BlendMode = OriginalBlendMode;
		CleanUpTrackedMaterial(*Material);
		Material.Reset();
	};

	BeginPendingCache(*Material);
	FMaterialResource* Resource = Material->GetMaterialResource(GetCachedShaderPlatform());
	UTEST_TRUE(TEXT("The resource is pending on its translation lookup"), Resource && Tracker.IsPending(*Resource));
	UTEST_NOT_NULL(TEXT("The resource has a translation lookup"), Tracker.FindTranslationLookup(*Resource));
	// Nothing changed since the lookup began, so the current inputs give the key it hashed.
	FIoHash LookupKey;
	const FMaterialShaderMapId ShaderMapId = BuildCurrentShaderMapId(*Resource, &LookupKey);
	UTEST_TRUE(TEXT("Unchanged inputs give the lookup's key"), MaterialTranslation::FindOrComputeMIRTranslationDDCKeyHash(*Resource, ShaderMapId) == LookupKey);

	// The blend mode is a shader parameter. Written raw, so no edit hook sees it: only comparing the parameters can.
	// Parameters only enter the key through the shader types of the shader map id, so on some shader platforms the
	// blend mode leaves the key unchanged. Compare against the key the current inputs build, not against the lookup's.
	Material->BlendMode = OriginalBlendMode == BLEND_Opaque ? BLEND_Translucent : BLEND_Opaque;
	const FIoHash ChangedKey = ComputeUntrackedTranslationKey(*Resource, ShaderMapId);
	if (ChangedKey == LookupKey)
	{
		AddInfo(TEXT("The blend mode is not part of the translation key on this shader platform."));
	}
	UTEST_TRUE(TEXT("A changed shader parameter gives the key the current inputs build"),
		MaterialTranslation::FindOrComputeMIRTranslationDDCKeyHash(*Resource, ShaderMapId) == ChangedKey);
	Material->BlendMode = OriginalBlendMode;
	UTEST_TRUE(TEXT("The restored parameter gives the lookup's key again"), MaterialTranslation::FindOrComputeMIRTranslationDDCKeyHash(*Resource, ShaderMapId) == LookupKey);
	// Else the keys above were rebuilt, not reused, and would match anyway.
	UTEST_TRUE(TEXT("The resource kept its lookup throughout"), Tracker.IsPending(*Resource) && Tracker.FindTranslationLookup(*Resource));

	Tracker.FinishPendingFor(*Material);
	UTEST_FALSE(TEXT("The translation finished the resource"), Tracker.IsPending(*Resource));
	return true;
}

// With Engine's Substrate translator installed, the MIR DDC key is the shader map key, the MIR suffix and the MIR
// translation version, with nothing added: only translations with the default Substrate translator get their own keys.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationKeyWithEngineTranslatorsTest,
	"System.Engine.Materials.AsyncCacheRecovery.TranslationKeyWithEngineTranslators",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationKeyWithEngineTranslatorsTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAsyncCacheRecoveryTests;

	TStrongObjectPtr<UMaterial> Material(CreateMirMaterial());
	FMaterialResource Resource;
	Resource.SetMaterial(Material.Get(), nullptr, GMaxRHIShaderPlatform, EMaterialQualityLevel::High);
	FMaterialShaderMapId ShaderMapId;
	Resource.BuildShaderMapId(ShaderMapId, nullptr);
	ShaderMapId.bUsingNewHLSLGenerator = true;

	TUtf8StringBuilder<2048> ExpectedKey;
	ExpectedKey << GetMaterialShaderMapKeyString(ShaderMapId, FConservativeShaderParameters(&Resource), GMaxRHIShaderPlatform, false);
	ExpectedKey << UTF8TEXTVIEW("_MIR_");
	GMaterialIRTranslationDDCVersion.AppendString(ExpectedKey, EGuidFormats::Digits);

	UTEST_TRUE(TEXT("The key has nothing added for the default Substrate translator"),
		MaterialTranslation::FindOrComputeMIRTranslationDDCKeyHash(Resource, ShaderMapId) == FIoHash::HashBuffer(MakeMemoryView(ExpectedKey)));
	return true;
}

// A time sliced ProcessReady finishes at least one ready cache per call and leaves the rest for later calls.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAsyncCacheFinishBudgetTest,
	"System.Engine.Materials.AsyncCacheRecovery.FinishBudget",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAsyncCacheFinishBudgetTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAsyncCacheRecoveryTests;
	// The tracked paths only run with the feature on: keep it on whatever the configured value.
	const TGuardConsoleVariable<bool> AsyncTranslationOnLoad(TEXT("r.Material.AsyncTranslationOnLoad"), true);

	FMaterialAsyncCacheTracker& Tracker = FMaterialAsyncCacheTracker::Get();
	TStrongObjectPtr<UMaterial> MaterialA(CreateMirMaterial());
	TStrongObjectPtr<UMaterial> MaterialB(CreateMirMaterial());
	FString SkipReason;
	if (!CanLeaveCachePending(*MaterialA, SkipReason))
	{
		AddInfo(FString::Printf(TEXT("Skipped: %s."), *SkipReason));
		MaterialA->MarkAsGarbage();
		MaterialB->MarkAsGarbage();
		return true;
	}
	ON_SCOPE_EXIT
	{
		CleanUpTrackedMaterial(*MaterialA);
		CleanUpTrackedMaterial(*MaterialB);
		MaterialA.Reset();
		MaterialB.Reset();
	};

	BeginPendingCache(*MaterialA);
	BeginPendingCache(*MaterialB);
	FMaterialResource* ResourceA = MaterialA->GetMaterialResource(GetCachedShaderPlatform());
	FMaterialResource* ResourceB = MaterialB->GetMaterialResource(GetCachedShaderPlatform());
	UTEST_NOT_NULL(TEXT("Material A has a resource"), ResourceA);
	UTEST_NOT_NULL(TEXT("Material B has a resource"), ResourceB);
	UTEST_TRUE(TEXT("Both resources are pending"), Tracker.IsPending(*ResourceA) && Tracker.IsPending(*ResourceB));

	// Wait until both lookups completed, so both are ready to finish.
	const double WaitEnd = FPlatformTime::Seconds() + 30.0;
	auto IsLookupComplete = [&Tracker](const FMaterialResource& Resource)
	{
		const FMaterialTranslationAsyncLookup* Lookup = Tracker.FindTranslationLookup(Resource);
		return !Lookup || MaterialTranslation::IsMaterialTranslationAsyncLookupComplete(*Lookup);
	};
	while (!(IsLookupComplete(*ResourceA) && IsLookupComplete(*ResourceB)) && FPlatformTime::Seconds() < WaitEnd)
	{
		FPlatformProcess::Sleep(0.01f);
	}
	UTEST_TRUE(TEXT("Both lookups completed"), IsLookupComplete(*ResourceA) && IsLookupComplete(*ResourceB));

	// A time slice any finish exceeds: one per call.
	const float TimeSlice = 1e-9f;
	Tracker.ProcessReady(TimeSlice);
	UTEST_TRUE(TEXT("A time sliced call finishes at most one of them"), Tracker.IsPending(*ResourceA) || Tracker.IsPending(*ResourceB));
	// Unrelated ready caches may be queued before them, so call until both finished rather than a fixed number of times.
	const double FinishEnd = FPlatformTime::Seconds() + 30.0;
	while ((Tracker.IsPending(*ResourceA) || Tracker.IsPending(*ResourceB)) && FPlatformTime::Seconds() < FinishEnd)
	{
		Tracker.ProcessReady(TimeSlice);
	}
	UTEST_FALSE(TEXT("Later time sliced calls finish the rest"), Tracker.IsPending(*ResourceA) || Tracker.IsPending(*ResourceB));
	return true;
}

// Proves PreSave fails its check rather than save stale shader map derived data: with -MaterialAsyncUnfinishedSaveFatalProbe, this saves a
// material whose cache is pending inside a replacement cache scope, where FinishPendingShaderMaps defers by design. That must stop the process
// on the check 'PreSave: <owner> is not finished'. A marker is logged and flushed first for the external harness. Run in a dedicated process.
// Without the parameter, or when checks are compiled out, it does nothing.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAsyncCacheUnfinishedSaveFatalProbeTest,
	"System.Engine.Materials.AsyncCacheRecovery.UnfinishedSaveFatalProbe",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAsyncCacheUnfinishedSaveFatalProbeTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAsyncCacheRecoveryTests;
	// The tracked paths only run with the feature on: keep it on whatever the configured value.
	const TGuardConsoleVariable<bool> AsyncTranslationOnLoad(TEXT("r.Material.AsyncTranslationOnLoad"), true);

	if (!FParse::Param(FCommandLine::Get(), TEXT("MaterialAsyncUnfinishedSaveFatalProbe")))
	{
		AddInfo(TEXT("Skipped: only runs with -MaterialAsyncUnfinishedSaveFatalProbe, in a dedicated process."));
		return true;
	}
	if (!DO_CHECK)
	{
		AddInfo(TEXT("Skipped: checks are compiled out, so the save is not fatal."));
		return true;
	}

	FMaterialAsyncCacheTracker& Tracker = FMaterialAsyncCacheTracker::Get();
	TStrongObjectPtr<UMaterial> Material(CreateMirMaterial());
	ON_SCOPE_EXIT
	{
		CleanUpTrackedMaterial(*Material);
		Material.Reset();
	};
	FString SkipReason;
	if (!CanLeaveCachePending(*Material, SkipReason))
	{
		// The harness must not mistake a skip for a pass: no marker, and an error.
		AddError(FString::Printf(TEXT("The fatal probe cannot run: %s."), *SkipReason));
		return false;
	}

	BeginPendingCache(*Material);
	UTEST_TRUE(TEXT("The derived data is deferred"), Tracker.DeferShaderMapDerivedData(*Material));
	{
		FMaterialAsyncCacheTracker::FResourceCacheScope Scope(*Material);
		UE_LOGF(LogMaterialAsyncCacheRecoveryTests, Display, "MaterialAsyncUnfinishedSaveFatalProbe: saving owner=%ls expect='PreSave: %ls is not finished'",
			*Material->GetPathName(), *Material->GetPathName());
		GLog->Flush();

		FObjectSaveContextData SaveData;
		FObjectPreSaveContext SaveContext(SaveData);
		Material->PreSave(SaveContext);
	}

	// Only reached when the check did not stop the process.
	UE_LOGF(LogMaterialAsyncCacheRecoveryTests, Error, "MaterialAsyncUnfinishedSaveFatalProbe: survived owner=%ls", *Material->GetPathName());
	GLog->Flush();
	AddError(TEXT("Saving an unfinished material did not stop on the production check."));
	return false;
}

// A FResourceCacheScope of an owner without pending, cancelled or deferred state must stay inactive: otherwise every resource cache in the
// editor would mark its owner as recaching, and derived data updates would be deferred for owners the tracker never publishes.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAsyncCacheInactiveResourceCacheScopeTest,
	"System.Engine.Materials.AsyncCacheRecovery.ResourceCacheScopeInactiveWithoutTrackedState",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAsyncCacheInactiveResourceCacheScopeTest::RunTest(const FString& Parameters)
{
	TStrongObjectPtr<UMaterial> Material(NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient));
	FMaterialAsyncCacheTracker& Tracker = FMaterialAsyncCacheTracker::Get();
	ON_SCOPE_EXIT
	{
		// Updates the derived data if the scope wrongly deferred it, so the outstanding count is back to its baseline.
		Tracker.FinishPendingFor(*Material);
		Material->MarkAsGarbage();
		Material.Reset();
	};

	const int32 NumOutstandingBefore = Tracker.GetNumPending();
	UTEST_FALSE(TEXT("The material has no pending shader maps"), Material->HasPendingShaderMaps());

	{
		FMaterialAsyncCacheTracker::FResourceCacheScope Scope(*Material);
		UTEST_FALSE(TEXT("An inactive scope does not make derived data deferrable"), Tracker.DeferShaderMapDerivedData(*Material));
	}

	UTEST_FALSE(TEXT("The derived data is not deferred"), Tracker.IsDerivedDataDeferred(*Material));
	UTEST_EQUAL(TEXT("Nothing is outstanding for the material"), Tracker.GetNumPending(), NumOutstandingBefore);

	return true;
}

// The iteration fallback of FObjectCacheContext::GetMaterialsAffectedByMaterials must find the instances inheriting from an updated instance:
// it filters candidates by base material, which an updated instance is not.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FObjectCacheContextAffectedByInstanceIterationTest,
	"System.Engine.Materials.ObjectCacheContext.IterationFindsDescendantsOfUpdatedInstance",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FObjectCacheContextAffectedByInstanceIterationTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAsyncCacheRecoveryTests;

	TStrongObjectPtr<UMaterial> Base(NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient));
	TStrongObjectPtr<UMaterialInstanceConstant> Parent(CreateInstance(Base.Get()));
	TStrongObjectPtr<UMaterialInstanceConstant> Child(CreateInstance(Parent.Get()));
	TStrongObjectPtr<UMaterialInstanceConstant> GrandChild(CreateInstance(Child.Get()));
	TStrongObjectPtr<UMaterialInstanceConstant> Sibling(CreateInstance(Base.Get()));

	ON_SCOPE_EXIT
	{
		Sibling->MarkAsGarbage();
		GrandChild->MarkAsGarbage();
		Child->MarkAsGarbage();
		Parent->MarkAsGarbage();
		Base->MarkAsGarbage();
		Sibling.Reset();
		GrandChild.Reset();
		Child.Reset();
		Parent.Reset();
		Base.Reset();
	};

	UMaterialInterface* UpdatedMaterials[] = { Parent.Get() };
	TSet<UMaterialInterface*> AffectedMaterials;
	ObjectCacheContextImpl::GetMaterialsAffectedByMaterials_Iteration(UpdatedMaterials, AffectedMaterials);

	TestTrue(TEXT("The updated instance is affected"), AffectedMaterials.Contains(Parent.Get()));
	TestTrue(TEXT("A child of the updated instance is affected"), AffectedMaterials.Contains(Child.Get()));
	TestTrue(TEXT("A grandchild of the updated instance is affected"), AffectedMaterials.Contains(GrandChild.Get()));
	TestFalse(TEXT("A sibling of the updated instance is not affected"), AffectedMaterials.Contains(Sibling.Get()));
	TestFalse(TEXT("The base material of the updated instance is not affected"), AffectedMaterials.Contains(Base.Get()));
	TestEqual(TEXT("Only the updated instance and its descendants are affected"), AffectedMaterials.Num(), 3);

	return true;
}

namespace MaterialAsyncCacheRecoveryTests
{
	/** How a base material whose pending cache an edit cancelled caches again. */
	enum class ERecoveryRoute : uint8
	{
		/** A native PostEditChangeProperty of a property that does not recompile (PhysMaterial). */
		EditEnd,
		/** A direct ForceRecompileForRendering, without any PostEditChangeProperty. */
		DirectRecache,
		/** The next ProcessReady, as the shader compiling manager tick runs it. */
		Tick,
	};

	static const TCHAR* LexToString(ERecoveryRoute Route)
	{
		switch (Route)
		{
		case ERecoveryRoute::EditEnd:
			return TEXT("edit end");
		case ERecoveryRoute::DirectRecache:
			return TEXT("direct recache");
		default:
			return TEXT("tick");
		}
	}

	static bool CreateTestTextures(FAutomationTestBase& Test, UTexture2D*& OutTextureTrue, UTexture2D*& OutTextureFalse)
	{
		OutTextureTrue = UTexture2D::CreateTransient(1, 1);
		OutTextureFalse = UTexture2D::CreateTransient(1, 1);
		if (!OutTextureTrue || !OutTextureFalse)
		{
			Test.AddError(TEXT("The transient test textures could not be created."));
			return false;
		}
		// Engine fallback textures may have invalid lighting guids. Never mutate those shared assets for a fixture.
		OutTextureTrue->SetLightingGuid(FGuid::NewGuid());
		OutTextureFalse->SetLightingGuid(FGuid::NewGuid());
		return true;
	}
}

// A pending base material cache cancelled by a graph edit (the cancellation hook MaterialEditingLibrary calls, then a swap of the parameter
// the output reads, which leaves the shader map id unchanged) must cache the edited graph under a renewed key, whichever route caches it
// again. Checks the actual content: the stored shader map's uniform expressions must be those of a DDC-free translation of the edited graph,
// and the translation DDC must hold nothing new under the cancelled key. The old key either misses, where a stale recache would Put the edited
// graph under it, or holds a translation of the original graph (seeded from another material with the same graph), which a stale recache
// would consume. Writes to the translation DDC: only run with an isolated DDC.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAsyncCacheGraphSwapContentTest,
	"System.Engine.Materials.AsyncCacheRecovery.GraphSwapRecoveryCachesEditedGraphUnderRenewedKey",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAsyncCacheGraphSwapContentTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAsyncCacheRecoveryTests;
	// The tracked paths only run with the feature on: keep it on whatever the configured value.
	const TGuardConsoleVariable<bool> AsyncTranslationOnLoad(TEXT("r.Material.AsyncTranslationOnLoad"), true);

	// Only the hierarchy backend counts detached modern Put requests in WaitForIdle.
	const IConsoleVariable* UseQueue = IConsoleManager::Get().FindConsoleVariable(TEXT("DDC.UseQueue"));
	if (UseQueue && UseQueue->GetBool())
	{
		AddInfo(TEXT("Skipped: the old-key absence check requires DDC.UseQueue=0 to drain detached writes."));
		return true;
	}

	FMaterialAsyncCacheTracker& Tracker = FMaterialAsyncCacheTracker::Get();

	auto RunVariant = [this, &Tracker](ERecoveryRoute Route, bool bSeedOldKey) -> bool
	{
		const FString VariantName = FString::Printf(TEXT("%s, old key %s"), LexToString(Route), bSeedOldKey ? TEXT("hit") : TEXT("miss"));
		AddInfo(FString::Printf(TEXT("Variant: %s."), *VariantName));

		FGraphSwapFixture Fixture = CreateGraphSwapFixture();
		UMaterial& Material = *Fixture.Material;
		FString SkipReason;
		if (!CanLeaveCachePending(Material, SkipReason))
		{
			AddInfo(FString::Printf(TEXT("Skipped (%s): %s."), *VariantName, *SkipReason));
			Material.MarkAsGarbage();
			return true;
		}

		TStrongObjectPtr<UMaterial> Seed;
		ON_SCOPE_EXIT
		{
			if (Seed)
			{
				CleanUpTrackedMaterial(*Seed);
				Seed.Reset();
			}
			CleanUpTrackedMaterial(*Fixture.Material);
			Fixture.Material.Reset();
		};

		const EShaderPlatform ShaderPlatform = GetCachedShaderPlatform();
		FIoHash SeededKey;
		FStoredTranslation SeededTranslation;
		if (bSeedOldKey)
		{
			// Another material with the same graph and a different state id translates graph A, which is copied under the key the tested
			// material will look up. Its own shader map is registered under its own id, so it cannot serve the tested material from memory.
			FGraphSwapFixture SeedFixture = CreateGraphSwapFixture();
			Seed = SeedFixture.Material;
			Seed->ForceRecompileForRendering(EMaterialShaderPrecompileMode::None);
			FMaterialResource* SeedResource = Seed->GetMaterialResource(ShaderPlatform);
			UTEST_NOT_NULL(TEXT("The seed material has a resource"), SeedResource);
			UTEST_FALSE(TEXT("The seed material is not pending"), Tracker.IsPending(*SeedResource));

			const FIoHash SeedKey = MaterialTranslation::FindOrComputeMIRTranslationDDCKeyHash(*SeedResource, BuildCurrentShaderMapId(*SeedResource));
			FStoredTranslation SeedTranslation;
			UTEST_TRUE(TEXT("The seed translation of graph A reached the DDC"), WaitForTranslationInDDC(SeedKey, *SeedResource, SeedTranslation));

			FMaterialResource ScratchResource;
			ScratchResource.SetMaterial(&Material, nullptr, ShaderPlatform, SeedResource->GetQualityLevel());
			SeededKey = MaterialTranslation::FindOrComputeMIRTranslationDDCKeyHash(ScratchResource, BuildCurrentShaderMapId(ScratchResource));
			UTEST_TRUE(TEXT("The seed and the tested material have different keys"), SeededKey != SeedKey);
			MaterialTranslation::PutMIRTranslationToDDC(SeededKey, ScratchResource, SeedTranslation.CompilationOutput, SeedTranslation.ShaderStringParameters, SeedTranslation.Environment);
			UTEST_TRUE(TEXT("The seeded translation is readable under the tested material's key"),
				WaitForTranslationInDDC(SeededKey, ScratchResource, SeededTranslation));
		}

		BeginPendingCache(Material);

		FMaterialResource* Resource = Material.GetMaterialResource(ShaderPlatform);
		UTEST_NOT_NULL(TEXT("The material has a resource for the current feature level's shader platform"), Resource);
		UTEST_TRUE(TEXT("The resource is pending on its translation lookup"), Tracker.IsPending(*Resource));

		const FGuid PendingStateId = Material.StateId;
		FIoHash PendingKey;
		const FMaterialShaderMapId PendingShaderMapId = BuildCurrentShaderMapId(*Resource, &PendingKey);
		const EMaterialQualityLevel::Type QualityLevel = Resource->GetQualityLevel();
		UTEST_TRUE(TEXT("The pending cache began with the material's current state id"), PendingShaderMapId.BaseMaterialId == PendingStateId);
		if (bSeedOldKey)
		{
			UTEST_TRUE(TEXT("The pending lookup is for the seeded key"), PendingKey == SeededKey);
		}

		FMaterialCompilationOutput ReferenceA;
		if (!TranslateReference(*this, Material, nullptr, ShaderPlatform, QualityLevel, PendingShaderMapId, ReferenceA))
		{
			return false;
		}
		if (bSeedOldKey)
		{
			UTEST_TRUE(TEXT("The seeded translation is graph A's"), HaveSameUniforms(SeededTranslation.CompilationOutput, ReferenceA));
		}

		UTEST_TRUE(TEXT("Reference translation and key inspection left the real resource pending before the edit"), Tracker.IsPending(*Resource));
		Fixture.SwapToB();
		Material.UpdateCachedExpressionData();
		UTEST_FALSE(TEXT("The graph edit cancelled the pending cache"), Tracker.IsPending(*Resource));
		UTEST_TRUE(TEXT("The graph edit did not renew the state id by itself"), Material.StateId == PendingStateId);
		UTEST_TRUE(TEXT("The graph edit alone leaves the shader map id unchanged, so only a renewal can tell the graphs apart"),
			BuildCurrentShaderMapId(*Resource) == PendingShaderMapId);
		UTEST_TRUE(TEXT("Refreshing the edited graph does not change the translation key without identity renewal"),
			MaterialTranslation::FindOrComputeMIRTranslationDDCKeyHash(*Resource, BuildCurrentShaderMapId(*Resource)) == PendingKey);

		FMaterialCompilationOutput ReferenceB;
		TRefCountPtr<FSharedShaderCompilerEnvironment> ReferenceBEnvironment;
		if (!TranslateReference(*this, Material, nullptr, ShaderPlatform, QualityLevel, PendingShaderMapId, ReferenceB, &ReferenceBEnvironment))
		{
			return false;
		}
		UTEST_FALSE(TEXT("The edited graph translates to different uniform expressions"), HaveSameUniforms(ReferenceA, ReferenceB));

		switch (Route)
		{
		case ERecoveryRoute::EditEnd:
		{
			FProperty* PhysMaterialProperty = FindFProperty<FProperty>(UMaterial::StaticClass(), GET_MEMBER_NAME_CHECKED(FMaterialEngineProperties, PhysMaterial));
			UTEST_NOT_NULL(TEXT("UMaterial has a PhysMaterial property"), PhysMaterialProperty);
			FPropertyChangedEvent PropertyChangedEvent(PhysMaterialProperty, EPropertyChangeType::ValueSet);
			Material.PostEditChangeProperty(PropertyChangedEvent);
			break;
		}
		case ERecoveryRoute::DirectRecache:
			Material.ForceRecompileForRendering(EMaterialShaderPrecompileMode::None);
			break;
		case ERecoveryRoute::Tick:
			Tracker.ProcessReady();
			break;
		}

		Resource = Material.GetMaterialResource(ShaderPlatform);
		UTEST_NOT_NULL(TEXT("The material still has a resource for the current feature level's shader platform"), Resource);
		UTEST_FALSE(TEXT("The recovery did not leave the resource pending"), Tracker.IsPending(*Resource));
		UTEST_TRUE(TEXT("The recovery renewed the graph identity captured by the cancelled cache"), Material.StateId != PendingStateId);

		const FMaterialShaderMap* ShaderMap = FinishShaderMap(*Resource);
		UTEST_NOT_NULL(TEXT("The recovered resource has a shader map"), ShaderMap);
		const FMaterialShaderMapId StoredShaderMapId = ShaderMap->GetShaderMapId();
		UTEST_TRUE(TEXT("The stored shader map uses the renewed graph identity"), StoredShaderMapId.BaseMaterialId == Material.StateId);
		UTEST_TRUE(TEXT("The stored shader map holds the edited graph's uniform expressions"),
			HaveSameUniforms(ShaderMap->GetCompilationOutput(), ReferenceB));
		UTEST_FALSE(TEXT("The stored shader map does not hold the original graph's uniform expressions"),
			HaveSameUniforms(ShaderMap->GetCompilationOutput(), ReferenceA));

		const FIoHash RenewedKey = MaterialTranslation::FindOrComputeMIRTranslationDDCKeyHash(*Resource, StoredShaderMapId);
		UTEST_TRUE(TEXT("The renewed key differs from the cancelled one"), RenewedKey != PendingKey);
		FStoredTranslation RenewedTranslation;
		UTEST_TRUE(TEXT("The recovery stored its translation under the renewed key"), WaitForTranslationInDDC(RenewedKey, *Resource, RenewedTranslation));
		UTEST_TRUE(TEXT("The renewed key holds the edited graph's translation"),
			HaveSameUniforms(RenewedTranslation.CompilationOutput, ReferenceB));
		TestStoredTranslationMatches(*this, TEXT("The renewed key's translation is the edited graph's"), RenewedTranslation, ShaderPlatform, ReferenceB, *ReferenceBEnvironment);

		// Drain all writes before checking absence: observing the new key alone does not rule out a delayed old-key Put.
		UE::DerivedData::GetCache().WaitForIdle();
		FStoredTranslation OldTranslation;
		const bool bOldKeyHit = ReadTranslationFromDDC(PendingKey, *Resource, OldTranslation);
		if (bSeedOldKey)
		{
			UTEST_TRUE(TEXT("The seeded translation is still under the cancelled key"), bOldKeyHit);
			UTEST_TRUE(TEXT("The cancelled key still holds the original graph's translation"),
				HaveSameUniforms(OldTranslation.CompilationOutput, ReferenceA));
		}
		else
		{
			UTEST_FALSE(TEXT("Nothing was stored under the cancelled key"), bOldKeyHit);
		}

		UMaterialInterface* Interfaces[] = { &Material };
		UTEST_TRUE(TEXT("The fixture has no unfinished tracked state"), DrainTracker(Interfaces));
		return true;
	};

	bool bAllPassed = true;
	for (const ERecoveryRoute Route : { ERecoveryRoute::EditEnd, ERecoveryRoute::DirectRecache, ERecoveryRoute::Tick })
	{
		bAllPassed &= RunVariant(Route, false);
		bAllPassed &= RunVariant(Route, true);
	}
	return bAllPassed;
}

// A static permutation instance whose cache is pending after load defers its shader map derived data. A direct parameter update context
// (no PostEditChangeProperty) then changes its static switch: UpdateStaticPermutation supersedes the pending cache and re-enters getters
// before caching the replacement. The deferred update must run once the replacement exists, so the instance's Lightmass texture guids are
// those of the new permutation's texture, not missing and not the replaced permutation's.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAsyncCacheStaticPermutationLightmassGuidsTest,
	"System.Engine.Materials.AsyncCacheRecovery.DirectStaticPermutationUpdateKeepsLightmassTextureGuids",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAsyncCacheStaticPermutationLightmassGuidsTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAsyncCacheRecoveryTests;
	// The tracked paths only run with the feature on: keep it on whatever the configured value.
	const TGuardConsoleVariable<bool> AsyncTranslationOnLoad(TEXT("r.Material.AsyncTranslationOnLoad"), true);

	UTexture2D* TextureTrue = nullptr;
	UTexture2D* TextureFalse = nullptr;
	if (!CreateTestTextures(*this, TextureTrue, TextureFalse))
	{
		return false;
	}
	TStrongObjectPtr<UTexture2D> KeepTextureTrue(TextureTrue);
	TStrongObjectPtr<UTexture2D> KeepTextureFalse(TextureFalse);
	const FGuid GuidTrue = TextureTrue->GetLightingGuid();
	const FGuid GuidFalse = TextureFalse->GetLightingGuid();

	FTextureSwitchFixture Base = CreateTextureSwitchFixture(TextureTrue, TextureFalse);
	FString SkipReason;
	if (!CanLeaveCachePending(*Base.Material, SkipReason))
	{
		AddInfo(FString::Printf(TEXT("Skipped: %s."), *SkipReason));
		CleanUpTrackedMaterial(*Base.Material);
		return true;
	}

	FMaterialAsyncCacheTracker& Tracker = FMaterialAsyncCacheTracker::Get();
	TStrongObjectPtr<UMaterialInstanceConstant> Instance(NewObject<UMaterialInstanceConstant>(GetTransientPackage(), NAME_None, RF_Transient));
	ON_SCOPE_EXIT
	{
		CleanUpTrackedInstance(*Instance);
		Instance.Reset();
		CleanUpTrackedMaterial(*Base.Material);
		Base.Material.Reset();
	};

	// As a loaded instance overriding the switch to false: the permutation samples TextureFalse, and is cached pending as PostLoad does.
	Instance->GetPartial<FMaterialInstanceConstantBuildData>().SetParentEditorOnly(Base.Material.Get(), false);
	Instance->GetPartial<FMaterialInstanceBuildData>().SetStaticSwitchParameterValueEditorOnly(FMaterialParameterInfo(TextureSwitchName), false);
	{
		FMaterialAsyncCacheTracker::FAllowPendingScope AllowPending;
		Instance->InitStaticPermutation(EMaterialShaderPrecompileMode::None);
	}
	UTEST_TRUE(TEXT("The instance has a static permutation"), Instance->bHasStaticPermutationResource != 0);

	const EShaderPlatform ShaderPlatform = GetCachedShaderPlatform();
	FMaterialResource* Resource = Instance->GetMaterialResource(ShaderPlatform);
	UTEST_NOT_NULL(TEXT("The instance has its own resource"), Resource);
	UTEST_TRUE(TEXT("The instance's resource is pending on its translation lookup"), Tracker.IsPending(*Resource));
	UTEST_TRUE(TEXT("The instance's derived data is deferred, as PostLoad does"), Tracker.DeferShaderMapDerivedData(*Instance));

	{
		FMaterialInstanceParameterUpdateContext UpdateContext(Instance.Get());
		UpdateContext.SetParameterValueEditorOnly(FMaterialParameterInfo(TextureSwitchName), MakeSwitchValue(*Base.Switch, true));
	}

	Resource = Instance->GetMaterialResource(ShaderPlatform);
	UTEST_NOT_NULL(TEXT("The instance still has its own resource"), Resource);
	UTEST_FALSE(TEXT("The replacement is not pending"), Tracker.IsPending(*Resource));
	UTEST_NOT_NULL(TEXT("The replacement has a shader map"), FinishShaderMap(*Resource));

	UMaterialInterface* Interfaces[] = { Instance.Get(), Base.Material.Get() };
	UTEST_TRUE(TEXT("The fixture has no unfinished tracked state"), DrainTracker(Interfaces));
	UTEST_FALSE(TEXT("The instance's derived data is no longer deferred"), Tracker.IsDerivedDataDeferred(*Instance));

	TArray<UTexture*> UsedTextures;
	Instance->GetUsedTextures(UsedTextures, TOptional<EMaterialQualityLevel::Type>(), TOptional<EShaderPlatform>());
	UTEST_TRUE(TEXT("The updated permutation samples the switch's true texture"), UsedTextures.Contains(TextureTrue));
	UTEST_FALSE(TEXT("The updated permutation does not sample the replaced permutation's texture"), UsedTextures.Contains(TextureFalse));

	int32 NumGuidTrue = 0;
	int32 NumGuidFalse = 0;
	GetInstanceOnlyTextureGuidCounts(*Instance, GuidTrue, GuidFalse, NumGuidTrue, NumGuidFalse);
	UTEST_TRUE(TEXT("The instance's Lightmass texture guids include the updated permutation's texture"), NumGuidTrue > 0);
	UTEST_EQUAL(TEXT("The instance's Lightmass texture guids do not include the replaced permutation's texture"), NumGuidFalse, 0);

	return true;
}

// An edit of its base cancels a static permutation instance's pending cache, then the instance is reparented back and forth between two bases
// (MaterialEditingLibrary's SetMaterialInstanceParent), with an edit of the other base in between. Recovery must terminate, cache the instance
// under its final base's current identity with the final permutation's Lightmass texture guids, and renew the base whose edit was captured.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAsyncCacheReparentAfterCancelTest,
	"System.Engine.Materials.AsyncCacheRecovery.RepeatedReparentAfterBaseEditTerminatesWithFinalBaseIdentity",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAsyncCacheReparentAfterCancelTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAsyncCacheRecoveryTests;
	// The tracked paths only run with the feature on: keep it on whatever the configured value.
	const TGuardConsoleVariable<bool> AsyncTranslationOnLoad(TEXT("r.Material.AsyncTranslationOnLoad"), true);

	UTexture2D* TextureTrue = nullptr;
	UTexture2D* TextureFalse = nullptr;
	if (!CreateTestTextures(*this, TextureTrue, TextureFalse))
	{
		return false;
	}
	TStrongObjectPtr<UTexture2D> KeepTextureTrue(TextureTrue);
	TStrongObjectPtr<UTexture2D> KeepTextureFalse(TextureFalse);

	FTextureSwitchFixture BaseA = CreateTextureSwitchFixture(TextureTrue, TextureFalse);
	FTextureSwitchFixture BaseB = CreateTextureSwitchFixture(TextureTrue, TextureFalse);
	FString SkipReason;
	if (!CanLeaveCachePending(*BaseA.Material, SkipReason))
	{
		AddInfo(FString::Printf(TEXT("Skipped: %s."), *SkipReason));
		CleanUpTrackedMaterial(*BaseA.Material);
		CleanUpTrackedMaterial(*BaseB.Material);
		return true;
	}

	FMaterialAsyncCacheTracker& Tracker = FMaterialAsyncCacheTracker::Get();
	TStrongObjectPtr<UMaterialInstanceConstant> Instance(NewObject<UMaterialInstanceConstant>(GetTransientPackage(), NAME_None, RF_Transient));
	ON_SCOPE_EXIT
	{
		CleanUpTrackedInstance(*Instance);
		Instance.Reset();
		CleanUpTrackedMaterial(*BaseA.Material);
		CleanUpTrackedMaterial(*BaseB.Material);
		BaseA.Material.Reset();
		BaseB.Material.Reset();
	};

	Instance->GetPartial<FMaterialInstanceConstantBuildData>().SetParentEditorOnly(BaseA.Material.Get(), false);
	Instance->GetPartial<FMaterialInstanceBuildData>().SetStaticSwitchParameterValueEditorOnly(FMaterialParameterInfo(TextureSwitchName), true);
	{
		FMaterialAsyncCacheTracker::FAllowPendingScope AllowPending;
		Instance->InitStaticPermutation(EMaterialShaderPrecompileMode::None);
	}

	const EShaderPlatform ShaderPlatform = GetCachedShaderPlatform();
	FMaterialResource* Resource = Instance->GetMaterialResource(ShaderPlatform);
	UTEST_NOT_NULL(TEXT("The instance has its own resource"), Resource);
	UTEST_TRUE(TEXT("The instance's resource is pending on its translation lookup"), Tracker.IsPending(*Resource));
	UTEST_TRUE(TEXT("The instance's derived data is deferred, as PostLoad does"), Tracker.DeferShaderMapDerivedData(*Instance));

	const FGuid BaseAStateId = BaseA.Material->StateId;

	CancelPendingMaterialCachesForEdit(*BaseA.Material);
	UTEST_FALSE(TEXT("The base edit cancelled the instance's pending cache"), Tracker.IsPending(*Resource));

	{
		FMaterialUpdateContext UpdateContext;
		Instance->GetPartial<FMaterialInstanceConstantBuildData>().SetParentEditorOnly(BaseB.Material.Get());
	}
	// Nothing reads BaseB pending anymore: this edit must not leave a cancellation that never recaches.
	CancelPendingMaterialCachesForEdit(*BaseB.Material);
	{
		FMaterialUpdateContext UpdateContext;
		Instance->GetPartial<FMaterialInstanceConstantBuildData>().SetParentEditorOnly(BaseA.Material.Get());
	}
	{
		FMaterialUpdateContext UpdateContext;
		Instance->GetPartial<FMaterialInstanceConstantBuildData>().SetParentEditorOnly(BaseB.Material.Get());
	}

	UMaterialInterface* Interfaces[] = { Instance.Get(), BaseA.Material.Get(), BaseB.Material.Get() };
	UTEST_TRUE(TEXT("Recovery terminates: the fixture has no unfinished tracked state"), DrainTracker(Interfaces));
	UTEST_TRUE(TEXT("The instance ends on the second base"), Instance->Parent == BaseB.Material.Get());

	Resource = Instance->GetMaterialResource(ShaderPlatform);
	UTEST_NOT_NULL(TEXT("The instance still has its own resource"), Resource);
	UTEST_FALSE(TEXT("The instance's resource is not pending"), Tracker.IsPending(*Resource));
	const FMaterialShaderMap* ShaderMap = FinishShaderMap(*Resource);
	UTEST_NOT_NULL(TEXT("The instance's resource has a shader map"), ShaderMap);
	UTEST_TRUE(TEXT("The instance's stored shader map uses its final base's current identity"),
		ShaderMap->GetShaderMapId().BaseMaterialId == BaseB.Material->StateId);
	UTEST_TRUE(TEXT("The base whose edit cancelled the instance's cache got a new identity"), BaseA.Material->StateId != BaseAStateId);
	UTEST_FALSE(TEXT("The instance's derived data is no longer deferred"), Tracker.IsDerivedDataDeferred(*Instance));

	int32 NumGuidTrue = 0;
	int32 NumGuidFalse = 0;
	GetInstanceOnlyTextureGuidCounts(*Instance, TextureTrue->GetLightingGuid(), TextureFalse->GetLightingGuid(), NumGuidTrue, NumGuidFalse);
	UTEST_TRUE(TEXT("The instance's Lightmass texture guids include its permutation's texture"), NumGuidTrue > 0);
	UTEST_EQUAL(TEXT("The instance's Lightmass texture guids do not include the other texture"), NumGuidFalse, 0);

	return true;
}

// A completed static permutation instance keeps its shader map while its base's pending cache is cancelled by a graph edit and recovered
// under a renewed base identity (renewal does not recompile completed instances). The explicit recompile MaterialEditingLibrary's
// RecompileMaterial does (an update context around PreEditChange/PostEditChange of the base) must then cache the instance under the base's
// current identity with the edited graph's content.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAsyncCacheCompletedInstanceRecompileTest,
	"System.Engine.Materials.AsyncCacheRecovery.ExplicitRecompilePropagatesRecoveredBaseToCompletedInstance",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAsyncCacheCompletedInstanceRecompileTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAsyncCacheRecoveryTests;
	// The tracked paths only run with the feature on: keep it on whatever the configured value.
	const TGuardConsoleVariable<bool> AsyncTranslationOnLoad(TEXT("r.Material.AsyncTranslationOnLoad"), true);

	FGraphSwapFixture Base = CreateGraphSwapFixture();
	FString SkipReason;
	if (!CanLeaveCachePending(*Base.Material, SkipReason))
	{
		AddInfo(FString::Printf(TEXT("Skipped: %s."), *SkipReason));
		Base.Material->MarkAsGarbage();
		return true;
	}

	FMaterialAsyncCacheTracker& Tracker = FMaterialAsyncCacheTracker::Get();
	TStrongObjectPtr<UMaterialInstanceConstant> Instance(NewObject<UMaterialInstanceConstant>(GetTransientPackage(), NAME_None, RF_Transient));
	ON_SCOPE_EXIT
	{
		CleanUpTrackedInstance(*Instance);
		Instance.Reset();
		CleanUpTrackedMaterial(*Base.Material);
		Base.Material.Reset();
	};

	const EShaderPlatform ShaderPlatform = GetCachedShaderPlatform();

	// The completed instance, cached without a FAllowPendingScope.
	Instance->GetPartial<FMaterialInstanceConstantBuildData>().SetParentEditorOnly(Base.Material.Get(), false);
	Instance->GetPartial<FMaterialInstanceBuildData>().SetStaticSwitchParameterValueEditorOnly(FMaterialParameterInfo(GraphSwitchName), true);
	Instance->InitStaticPermutation(EMaterialShaderPrecompileMode::None);
	UTEST_TRUE(TEXT("The instance has a static permutation"), Instance->bHasStaticPermutationResource != 0);
	FMaterialResource* InstanceResource = Instance->GetMaterialResource(ShaderPlatform);
	UTEST_NOT_NULL(TEXT("The instance has its own resource"), InstanceResource);
	UTEST_FALSE(TEXT("The instance is not pending"), Tracker.IsPending(*InstanceResource));
	const FMaterialShaderMap* InstanceShaderMap = FinishShaderMap(*InstanceResource);
	UTEST_NOT_NULL(TEXT("The completed instance has a shader map"), InstanceShaderMap);
	const FGuid OriginalStateId = Base.Material->StateId;
	UTEST_TRUE(TEXT("The completed instance uses the base's original identity"), InstanceShaderMap->GetShaderMapId().BaseMaterialId == OriginalStateId);

	FMaterialCompilationOutput ReferenceA;
	if (!TranslateReference(*this, *Base.Material, Instance.Get(), ShaderPlatform, InstanceResource->GetQualityLevel(), InstanceShaderMap->GetShaderMapId(), ReferenceA))
	{
		return false;
	}
	UTEST_TRUE(TEXT("The completed instance holds the original graph's uniform expressions"), HaveSameUniforms(InstanceShaderMap->GetCompilationOutput(), ReferenceA));

	// The base is pending after load, then edited and recovered at the end of a native edit.
	BeginPendingCache(*Base.Material);
	FMaterialResource* BaseResource = Base.Material->GetMaterialResource(ShaderPlatform);
	UTEST_NOT_NULL(TEXT("The base has a resource"), BaseResource);
	UTEST_TRUE(TEXT("The base's resource is pending on its translation lookup"), Tracker.IsPending(*BaseResource));

	Base.SwapToB();
	FProperty* PhysMaterialProperty = FindFProperty<FProperty>(UMaterial::StaticClass(), GET_MEMBER_NAME_CHECKED(FMaterialEngineProperties, PhysMaterial));
	UTEST_NOT_NULL(TEXT("UMaterial has a PhysMaterial property"), PhysMaterialProperty);
	FPropertyChangedEvent PropertyChangedEvent(PhysMaterialProperty, EPropertyChangeType::ValueSet);
	Base.Material->PostEditChangeProperty(PropertyChangedEvent);
	UTEST_TRUE(TEXT("The base's recovery renewed its identity"), Base.Material->StateId != OriginalStateId);

	// As UMaterialEditingLibrary::RecompileMaterial.
	{
		FMaterialUpdateContext UpdateContext;
		UpdateContext.AddMaterial(Base.Material.Get());
		Base.Material->PreEditChange(nullptr);
		Base.Material->PostEditChange();
	}

	InstanceResource = Instance->GetMaterialResource(ShaderPlatform);
	UTEST_NOT_NULL(TEXT("The instance still has its own resource"), InstanceResource);
	UTEST_FALSE(TEXT("The recompiled instance is not pending"), Tracker.IsPending(*InstanceResource));
	InstanceShaderMap = FinishShaderMap(*InstanceResource);
	UTEST_NOT_NULL(TEXT("The recompiled instance has a shader map"), InstanceShaderMap);
	UTEST_TRUE(TEXT("The recompiled instance uses the base's current identity"),
		InstanceShaderMap->GetShaderMapId().BaseMaterialId == Base.Material->StateId);

	FMaterialCompilationOutput ReferenceB;
	if (!TranslateReference(*this, *Base.Material, Instance.Get(), ShaderPlatform, InstanceResource->GetQualityLevel(), InstanceShaderMap->GetShaderMapId(), ReferenceB))
	{
		return false;
	}
	UTEST_FALSE(TEXT("The edited graph translates to different uniform expressions for the instance"), HaveSameUniforms(ReferenceA, ReferenceB));
	UTEST_TRUE(TEXT("The recompiled instance holds the edited graph's uniform expressions"), HaveSameUniforms(InstanceShaderMap->GetCompilationOutput(), ReferenceB));

	UMaterialInterface* Interfaces[] = { Instance.Get(), Base.Material.Get() };
	UTEST_TRUE(TEXT("The fixture has no unfinished tracked state"), DrainTracker(Interfaces));
	return true;
}

namespace MaterialAsyncCacheRecoveryTests
{
	static const FName InheritedSwitchName(TEXT("MaterialAsyncCacheInheritedSwitch"));
	static const FName ChildOwnSwitchName(TEXT("MaterialAsyncCacheChildOwnSwitch"));

	/**
	 * A MIR base material whose emissive output is ChildOwnSwitch, both inputs of which are InheritedSwitch, which reads ParamA when true and
	 * ParamB when false (its default). Overriding ChildOwnSwitch gives an instance its own static permutation without changing what it renders,
	 * so an instance overriding only ChildOwnSwitch translates differently depending on the InheritedSwitch value it inherits from its parent.
	 */
	struct FInheritedSwitchFixture
	{
		TStrongObjectPtr<UMaterial> Material;
	};

	static FInheritedSwitchFixture CreateInheritedSwitchFixture()
	{
		FInheritedSwitchFixture Fixture;
		Fixture.Material.Reset(CreateMirMaterial());
		UMaterial& Material = *Fixture.Material;

		UMaterialExpressionScalarParameter* ParamA = AddExpression<UMaterialExpressionScalarParameter>(Material);
		ParamA->ParameterName = TEXT("MaterialAsyncCacheInheritedA");
		ParamA->DefaultValue = 0.25f;
		ParamA->UpdateParameterGuid(true, false);

		UMaterialExpressionScalarParameter* ParamB = AddExpression<UMaterialExpressionScalarParameter>(Material);
		ParamB->ParameterName = TEXT("MaterialAsyncCacheInheritedB");
		ParamB->DefaultValue = 0.75f;
		ParamB->UpdateParameterGuid(true, false);

		UMaterialExpressionStaticSwitchParameter* InheritedSwitch = AddExpression<UMaterialExpressionStaticSwitchParameter>(Material);
		InheritedSwitch->ParameterName = InheritedSwitchName;
		InheritedSwitch->UpdateParameterGuid(true, false);
		InheritedSwitch->A.Connect(0, ParamA);
		InheritedSwitch->B.Connect(0, ParamB);

		UMaterialExpressionStaticSwitchParameter* ChildOwnSwitch = AddExpression<UMaterialExpressionStaticSwitchParameter>(Material);
		ChildOwnSwitch->ParameterName = ChildOwnSwitchName;
		ChildOwnSwitch->UpdateParameterGuid(true, false);
		ChildOwnSwitch->A.Connect(0, InheritedSwitch);
		ChildOwnSwitch->B.Connect(0, InheritedSwitch);

		Material.GetEditorOnlyData()->EmissiveColor.Connect(0, ChildOwnSwitch);
		// Compiles the base synchronously, so only the child instance below is ever pending.
		Material.PostEditChange();
		return Fixture;
	}

	/**
	 * Parent overrides InheritedSwitch to false, Child (of Parent) overrides only ChildOwnSwitch, so it owns its static permutation resources
	 * and inherits InheritedSwitch. Neither caches here.
	 */
	static void SetUpInheritingChain(UMaterial& Base, UMaterialInstanceConstant& Parent, UMaterialInstanceConstant& Child)
	{
		Parent.GetPartial<FMaterialInstanceConstantBuildData>().SetParentEditorOnly(&Base, false);
		Parent.GetPartial<FMaterialInstanceBuildData>().SetStaticSwitchParameterValueEditorOnly(FMaterialParameterInfo(InheritedSwitchName), false);
		Child.GetPartial<FMaterialInstanceConstantBuildData>().SetParentEditorOnly(&Parent, false);
		Child.GetPartial<FMaterialInstanceBuildData>().SetStaticSwitchParameterValueEditorOnly(FMaterialParameterInfo(ChildOwnSwitchName), true);
	}
}

// A parent instance's direct UpdateStaticPermutation with an external update context (no PostEditChangeProperty, no setter notification)
// changes a static switch that a child instance with its own static permutation inherits while the child's cache is pending after load.
// The child's pending cache was begun under the child's old shader map id (the inherited switch is part of it), so it must be cancelled
// before the parent's parameters change: a getter finishing the child before the context ends (and recompiles it) must cache it under its
// renewed id with the new permutation's translation, store nothing under the old key when it missed, and not consume what the old key held
// when it hit. The same-value variant changes the parent's parameters first (SetPermutationParameters, which notifies nothing) and then
// forces the update with unchanged parameters. Post-update checks are non-fatal so DDC content is reported whatever the cancellation did.
// Writes to the translation DDC: only run with an isolated DDC.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAsyncCacheInheritedStaticPermutationTest,
	"System.Engine.Materials.AsyncCacheRecovery.ParentStaticPermutationUpdateCancelsInheritingChildPendingCache",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAsyncCacheInheritedStaticPermutationTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAsyncCacheRecoveryTests;
	// The tracked paths only run with the feature on: keep it on whatever the configured value.
	const TGuardConsoleVariable<bool> AsyncTranslationOnLoad(TEXT("r.Material.AsyncTranslationOnLoad"), true);

	// Only the hierarchy backend counts detached modern Put requests in WaitForIdle.
	const IConsoleVariable* UseQueue = IConsoleManager::Get().FindConsoleVariable(TEXT("DDC.UseQueue"));
	if (UseQueue && UseQueue->GetBool())
	{
		AddInfo(TEXT("Skipped: the old-key absence check requires DDC.UseQueue=0 to drain detached writes."));
		return true;
	}

	FMaterialAsyncCacheTracker& Tracker = FMaterialAsyncCacheTracker::Get();

	auto RunVariant = [this, &Tracker](bool bForceSameValue, bool bSeedOldKey) -> bool
	{
		const FString VariantName = FString::Printf(TEXT("%s, old key %s"),
			bForceSameValue ? TEXT("forced same-value update") : TEXT("changed-value update"), bSeedOldKey ? TEXT("hit") : TEXT("miss"));
		AddInfo(FString::Printf(TEXT("Variant: %s."), *VariantName));

		FInheritedSwitchFixture Base = CreateInheritedSwitchFixture();
		FString SkipReason;
		if (!CanLeaveCachePending(*Base.Material, SkipReason))
		{
			AddInfo(FString::Printf(TEXT("Skipped (%s): %s."), *VariantName, *SkipReason));
			CleanUpTrackedMaterial(*Base.Material);
			return true;
		}

		TStrongObjectPtr<UMaterialInstanceConstant> Parent(NewObject<UMaterialInstanceConstant>(GetTransientPackage(), NAME_None, RF_Transient));
		TStrongObjectPtr<UMaterialInstanceConstant> Child(NewObject<UMaterialInstanceConstant>(GetTransientPackage(), NAME_None, RF_Transient));
		FInheritedSwitchFixture SeedBase;
		TStrongObjectPtr<UMaterialInstanceConstant> SeedParent;
		TStrongObjectPtr<UMaterialInstanceConstant> SeedChild;
		ON_SCOPE_EXIT
		{
			CleanUpTrackedInstance(*Child);
			Child.Reset();
			CleanUpTrackedInstance(*Parent);
			Parent.Reset();
			if (SeedChild)
			{
				CleanUpTrackedInstance(*SeedChild);
				SeedChild.Reset();
			}
			if (SeedParent)
			{
				CleanUpTrackedInstance(*SeedParent);
				SeedParent.Reset();
			}
			if (SeedBase.Material)
			{
				CleanUpTrackedMaterial(*SeedBase.Material);
				SeedBase.Material.Reset();
			}
			CleanUpTrackedMaterial(*Base.Material);
			Base.Material.Reset();
		};

		const EShaderPlatform ShaderPlatform = GetCachedShaderPlatform();
		SetUpInheritingChain(*Base.Material, *Parent, *Child);

		// The completed parent, cached without a FAllowPendingScope.
		Parent->InitStaticPermutation(EMaterialShaderPrecompileMode::None);
		UTEST_TRUE(TEXT("The parent has a static permutation"), Parent->bHasStaticPermutationResource != 0);
		FMaterialResource* ParentResource = Parent->GetMaterialResource(ShaderPlatform);
		UTEST_NOT_NULL(TEXT("The parent has its own resource"), ParentResource);
		UTEST_FALSE(TEXT("The parent is not pending"), Tracker.IsPending(*ParentResource));
		UTEST_NOT_NULL(TEXT("The parent has a shader map"), FinishShaderMap(*ParentResource));

		// Match InitStaticPermutation's inherited base properties before predicting its lookup key, without starting the lookup.
		Child->UpdateOverridableBaseProperties();
		// The key the child's cache will look up, computed through an untracked resource before the child caches.
		FMaterialResource ScratchResource;
		ScratchResource.SetMaterial(Base.Material.Get(), Child.Get(), ShaderPlatform, ParentResource->GetQualityLevel());
		FIoHash ExpectedOldKey;
		const FMaterialShaderMapId ExpectedOldShaderMapId = BuildCurrentShaderMapId(ScratchResource, &ExpectedOldKey);

		FStoredTranslation SeededTranslation;
		if (bSeedOldKey)
		{
			// The same chain on another base (a different state id, so a different shader map id than the tested child's: its shader map
			// cannot serve the tested child from memory) translates the old permutation, copied under the tested child's old key.
			SeedBase = CreateInheritedSwitchFixture();
			SeedParent.Reset(NewObject<UMaterialInstanceConstant>(GetTransientPackage(), NAME_None, RF_Transient));
			SeedChild.Reset(NewObject<UMaterialInstanceConstant>(GetTransientPackage(), NAME_None, RF_Transient));
			SetUpInheritingChain(*SeedBase.Material, *SeedParent, *SeedChild);
			SeedParent->InitStaticPermutation(EMaterialShaderPrecompileMode::None);
			SeedChild->InitStaticPermutation(EMaterialShaderPrecompileMode::None);
			FMaterialResource* SeedResource = SeedChild->GetMaterialResource(ShaderPlatform);
			UTEST_NOT_NULL(TEXT("The seed child has its own resource"), SeedResource);
			UTEST_FALSE(TEXT("The seed child is not pending"), Tracker.IsPending(*SeedResource));
			UTEST_NOT_NULL(TEXT("The seed child has a shader map"), FinishShaderMap(*SeedResource));

			FIoHash SeedKey;
			const FMaterialShaderMapId SeedShaderMapId = BuildCurrentShaderMapId(*SeedResource, &SeedKey);
			UTEST_FALSE(TEXT("The seed child's shader map id differs from the tested child's"), SeedShaderMapId == ExpectedOldShaderMapId);
			UTEST_TRUE(TEXT("The seed and the tested child have different keys"), SeedKey != ExpectedOldKey);
			FStoredTranslation SeedTranslation;
			UTEST_TRUE(TEXT("The seed translation of the old permutation reached the DDC"), WaitForTranslationInDDC(SeedKey, *SeedResource, SeedTranslation));

			MaterialTranslation::PutMIRTranslationToDDC(ExpectedOldKey, ScratchResource, SeedTranslation.CompilationOutput, SeedTranslation.ShaderStringParameters, SeedTranslation.Environment);
			UTEST_TRUE(TEXT("The seeded translation is readable under the tested child's old key"),
				WaitForTranslationInDDC(ExpectedOldKey, ScratchResource, SeededTranslation));
		}
		else
		{
			FStoredTranslation Unexpected;
			UTEST_FALSE(TEXT("The tested child's old key is genuinely unseeded"), ReadTranslationFromDDC(ExpectedOldKey, ScratchResource, Unexpected));
		}

		// As the child's PostLoad: its cache stays pending on its translation lookup.
		{
			FMaterialAsyncCacheTracker::FAllowPendingScope AllowPending;
			Child->InitStaticPermutation(EMaterialShaderPrecompileMode::None);
		}
		UTEST_TRUE(TEXT("The child has its own static permutation"), Child->bHasStaticPermutationResource != 0);
		FMaterialResource* ChildResource = Child->GetMaterialResource(ShaderPlatform);
		UTEST_NOT_NULL(TEXT("The child has its own resource"), ChildResource);
		UTEST_TRUE(TEXT("The child's resource is pending on its translation lookup"), Tracker.IsPending(*ChildResource));

		FIoHash OldKey;
		const FMaterialShaderMapId OldShaderMapId = BuildCurrentShaderMapId(*ChildResource, &OldKey);
		const EMaterialQualityLevel::Type QualityLevel = ChildResource->GetQualityLevel();
		UTEST_TRUE(TEXT("The pending cache began with the expected old shader map id"), OldShaderMapId == ExpectedOldShaderMapId);
		UTEST_TRUE(TEXT("The pending lookup is for the expected old key"), OldKey == ExpectedOldKey);

		FMaterialCompilationOutput ReferenceOld;
		if (!TranslateReference(*this, *Base.Material, Child.Get(), ShaderPlatform, QualityLevel, OldShaderMapId, ReferenceOld))
		{
			return false;
		}
		if (bSeedOldKey)
		{
			UTEST_TRUE(TEXT("The seeded translation is the old permutation's"), HaveSameUniforms(SeededTranslation.CompilationOutput, ReferenceOld));
		}

		FStaticParameterSet NewParameters = Parent->GetStaticParameters();
		FStaticSwitchParameter* InheritedSwitchParameter = NewParameters.StaticSwitchParameters.FindByPredicate([](const FStaticSwitchParameter& Parameter)
		{
			return Parameter.ParameterInfo.Name == InheritedSwitchName;
		});
		UTEST_NOT_NULL(TEXT("The parent overrides the inherited switch"), InheritedSwitchParameter);
		UTEST_TRUE(TEXT("The parent's override is false before the update"), InheritedSwitchParameter->bOverride && !InheritedSwitchParameter->Value);
		InheritedSwitchParameter->Value = true;

		FMaterialShaderMapId NewShaderMapId;
		FIoHash NewKey;
		FMaterialCompilationOutput ReferenceNew;
		TRefCountPtr<FSharedShaderCompilerEnvironment> ReferenceNewEnvironment;
		{
			FMaterialUpdateContext UpdateContext;
			FMaterialInstanceBasePropertyOverrides Overrides = Parent->BasePropertyOverrides;
			if (bForceSameValue)
			{
				// Changes the parameters without notifying anything, so the forced update below sees the same values.
				Parent->SetPermutationParameters(NewParameters, Overrides);
			}

			// Mandatory: nothing (key inspection, reference translation, the setter above) finished the child's cache before the update.
			UTEST_TRUE(TEXT("The child's resource is still pending immediately before the parent's update"), Tracker.IsPending(*ChildResource));
			if (bForceSameValue)
			{
				Parent->UpdateStaticPermutation(Parent->GetStaticParameters(), Overrides, true, &UpdateContext);
			}
			else
			{
				Parent->UpdateStaticPermutation(NewParameters, &UpdateContext);
			}

			NewShaderMapId = BuildCurrentShaderMapId(*ChildResource, &NewKey);
			TestFalse(TEXT("The parent's update changed the child's live shader map id"), NewShaderMapId == OldShaderMapId);
			TestTrue(TEXT("The parent's update changed the child's live key"), NewKey != OldKey);
			TestFalse(TEXT("The parent's update cancelled the child's pending cache"), Tracker.IsPending(*ChildResource));

			// Untracked: leaves the child's cache as the update left it.
			if (!TranslateReference(*this, *Base.Material, Child.Get(), ShaderPlatform, QualityLevel, NewShaderMapId, ReferenceNew, &ReferenceNewEnvironment))
			{
				return false;
			}
			UTEST_FALSE(TEXT("The inherited switch change translates to different uniform expressions"),
				HaveSameUniforms(ReferenceOld, ReferenceNew));

			// As a getter reading the child before the context ends and recompiles the inheriting instances.
			TArray<UTexture*> UsedTextures;
			Child->GetUsedTextures(UsedTextures, TOptional<EMaterialQualityLevel::Type>(), TOptional<EShaderPlatform>());

			FMaterialResource* FinishedResource = Child->GetMaterialResource(ShaderPlatform);
			TestNotNull(TEXT("The child still has its own resource when the getter returns"), FinishedResource);
			if (FinishedResource)
			{
				TestFalse(TEXT("The getter left nothing pending for the child"), Tracker.IsPending(*FinishedResource));
				// Checked before the context ends: it recompiles the child, which can release this shader map.
				const FMaterialShaderMap* FinishedShaderMap = FinishShaderMap(*FinishedResource);
				TestNotNull(TEXT("The child has a shader map when the getter returns"), FinishedShaderMap);
				if (FinishedShaderMap)
				{
					// The one a stale finish would have produced, before the context recompiles the child.
					const FMaterialShaderMapId FinishedShaderMapId = FinishedShaderMap->GetShaderMapId();
					TestTrue(TEXT("The child's getter-time shader map uses its renewed shader map id"), FinishedShaderMapId == NewShaderMapId);
					TestFalse(TEXT("The child's getter-time shader map does not use the cancelled shader map id"), FinishedShaderMapId == OldShaderMapId);
					TestTrue(TEXT("The child's getter-time shader map holds the new permutation's uniform expressions"),
						HaveSameUniforms(FinishedShaderMap->GetCompilationOutput(), ReferenceNew));
					TestFalse(TEXT("The child's getter-time shader map does not hold the old permutation's uniform expressions"),
						HaveSameUniforms(FinishedShaderMap->GetCompilationOutput(), ReferenceOld));
				}
			}
		}

		FMaterialResource* FinalResource = Child->GetMaterialResource(ShaderPlatform);
		UTEST_NOT_NULL(TEXT("The child still has its own resource"), FinalResource);
		const FMaterialShaderMap* FinalShaderMap = FinishShaderMap(*FinalResource);
		UTEST_NOT_NULL(TEXT("The child has a final shader map"), FinalShaderMap);
		TestTrue(TEXT("The child's final shader map uses its renewed shader map id"), FinalShaderMap->GetShaderMapId() == NewShaderMapId);

		// Drain all writes before checking the old key: observing the new key alone does not rule out a delayed old-key Put.
		UE::DerivedData::GetCache().WaitForIdle();
		FStoredTranslation OldTranslation;
		const bool bOldKeyHit = ReadTranslationFromDDC(OldKey, *FinalResource, OldTranslation);
		if (bSeedOldKey)
		{
			TestTrue(TEXT("The seeded translation is still under the cancelled key"), bOldKeyHit);
			TestTrue(TEXT("The cancelled key still holds the old permutation's translation"),
				bOldKeyHit && HaveSameUniforms(OldTranslation.CompilationOutput, ReferenceOld));
		}
		else
		{
			TestFalse(TEXT("Nothing was stored under the cancelled key"), bOldKeyHit);
			if (bOldKeyHit)
			{
				TestFalse(TEXT("The cancelled key does not hold the new permutation's translation"),
					HaveSameUniforms(OldTranslation.CompilationOutput, ReferenceNew));
			}
		}

		FStoredTranslation RenewedTranslation;
		const bool bRenewedKeyHit = WaitForTranslationInDDC(NewKey, *FinalResource, RenewedTranslation);
		TestTrue(TEXT("The new permutation's translation is stored under the renewed key"), bRenewedKeyHit);
		TestTrue(TEXT("The renewed key holds the new permutation's translation"),
			bRenewedKeyHit && HaveSameUniforms(RenewedTranslation.CompilationOutput, ReferenceNew));
		if (bRenewedKeyHit)
		{
			TestStoredTranslationMatches(*this, TEXT("The renewed key's translation is the new permutation's"), RenewedTranslation, ShaderPlatform, ReferenceNew, *ReferenceNewEnvironment);
		}

		UMaterialInterface* Interfaces[] = { Child.Get(), Parent.Get(), Base.Material.Get() };
		TestTrue(TEXT("The fixture has no unfinished tracked state"), DrainTracker(Interfaces));
		return true;
	};

	// The return values only report fatal fixture failures; non-fatal checks are recorded on the test.
	bool bAllRan = true;
	for (const bool bForceSameValue : { false, true })
	{
		bAllRan &= RunVariant(bForceSameValue, false);
		bAllRan &= RunVariant(bForceSameValue, true);
	}
	return bAllRan;
}

namespace MaterialAsyncCacheRecoveryTests
{
	/** The InheritedSwitch value the static parameters of Interface resolve to through its current parent chain. Reads no resource. */
	static bool GetResolvedInheritedSwitch(UMaterialInterface& Interface, bool& OutValue)
	{
		FStaticParameterSet StaticParameters;
		Interface.GetStaticParameterValues(StaticParameters);
		const FStaticSwitchParameter* Switch = StaticParameters.StaticSwitchParameters.FindByPredicate([](const FStaticSwitchParameter& Parameter)
		{
			return Parameter.ParameterInfo.Name == InheritedSwitchName;
		});
		if (!Switch)
		{
			return false;
		}
		OutValue = Switch->Value;
		return true;
	}
}

// A static permutation instance whose cache is pending after load is reparented directly, with no Modify, PreEditChange, manual
// cancellation or recache before: either the instance itself (SetParentEditorOnly without recaching shaders, which only reinitializes
// its resources) or an ancestor it inherits through (SetParentEditorOnly recaching the ancestor's shaders, inside the empty update context
// MaterialEditingLibrary's SetMaterialInstanceParent uses). The new parent overrides the inherited static switch to true where the old one
// overrides it to false, on the same base or on another one. The pending cache was begun under the old shader map id, so the reparent must
// cancel it before the parent changes: recovery (a getter, or the tracker on tick) must cache the instance under its new id and base with
// the new permutation's translation, store nothing under the old key when it missed, and not consume what the old key held when it hit.
// Post-reparent checks are non-fatal so DDC content is reported whatever the cancellation did.
// Writes to the translation DDC: only run with an isolated DDC.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAsyncCacheDirectReparentTest,
	"System.Engine.Materials.AsyncCacheRecovery.DirectReparentCancelsPendingStaticPermutationCaches",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAsyncCacheDirectReparentTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAsyncCacheRecoveryTests;
	// The tracked paths only run with the feature on: keep it on whatever the configured value.
	const TGuardConsoleVariable<bool> AsyncTranslationOnLoad(TEXT("r.Material.AsyncTranslationOnLoad"), true);

	// Only the hierarchy backend counts detached modern Put requests in WaitForIdle.
	const IConsoleVariable* UseQueue = IConsoleManager::Get().FindConsoleVariable(TEXT("DDC.UseQueue"));
	if (UseQueue && UseQueue->GetBool())
	{
		AddInfo(TEXT("Skipped: the old-key absence check requires DDC.UseQueue=0 to drain detached writes."));
		return true;
	}

	FMaterialAsyncCacheTracker& Tracker = FMaterialAsyncCacheTracker::Get();

	auto RunVariant = [this, &Tracker](bool bReparentAncestor, bool bCrossBase, bool bSeedOldKey, bool bTickRecovery) -> bool
	{
		const FString VariantName = FString::Printf(TEXT("%s, %s, old key %s, %s recovery"),
			bReparentAncestor ? TEXT("ancestor reparent recaching shaders") : TEXT("instance reparent without recaching shaders"),
			bCrossBase ? TEXT("cross-base") : TEXT("same-base"), bSeedOldKey ? TEXT("hit") : TEXT("miss"),
			bTickRecovery ? TEXT("tick") : TEXT("getter-time"));
		AddInfo(FString::Printf(TEXT("Variant: %s."), *VariantName));

		FInheritedSwitchFixture OldBase = CreateInheritedSwitchFixture();
		FString SkipReason;
		if (!CanLeaveCachePending(*OldBase.Material, SkipReason))
		{
			AddInfo(FString::Printf(TEXT("Skipped (%s): %s."), *VariantName, *SkipReason));
			CleanUpTrackedMaterial(*OldBase.Material);
			return true;
		}

		FInheritedSwitchFixture OtherBase;
		if (bCrossBase)
		{
			OtherBase = CreateInheritedSwitchFixture();
		}
		UMaterial* NewBase = bCrossBase ? OtherBase.Material.Get() : OldBase.Material.Get();

		TStrongObjectPtr<UMaterialInstanceConstant> OldParent(NewObject<UMaterialInstanceConstant>(GetTransientPackage(), NAME_None, RF_Transient));
		TStrongObjectPtr<UMaterialInstanceConstant> NewParent(NewObject<UMaterialInstanceConstant>(GetTransientPackage(), NAME_None, RF_Transient));
		TStrongObjectPtr<UMaterialInstanceConstant> Middle;
		TStrongObjectPtr<UMaterialInstanceConstant> Child(NewObject<UMaterialInstanceConstant>(GetTransientPackage(), NAME_None, RF_Transient));
		FInheritedSwitchFixture SeedBase;
		TStrongObjectPtr<UMaterialInstanceConstant> SeedParent;
		TStrongObjectPtr<UMaterialInstanceConstant> SeedChild;
		ON_SCOPE_EXIT
		{
			CleanUpTrackedInstance(*Child);
			Child.Reset();
			if (Middle)
			{
				CleanUpTrackedInstance(*Middle);
				Middle.Reset();
			}
			CleanUpTrackedInstance(*NewParent);
			NewParent.Reset();
			CleanUpTrackedInstance(*OldParent);
			OldParent.Reset();
			if (SeedChild)
			{
				CleanUpTrackedInstance(*SeedChild);
				SeedChild.Reset();
			}
			if (SeedParent)
			{
				CleanUpTrackedInstance(*SeedParent);
				SeedParent.Reset();
			}
			if (SeedBase.Material)
			{
				CleanUpTrackedMaterial(*SeedBase.Material);
				SeedBase.Material.Reset();
			}
			if (OtherBase.Material)
			{
				CleanUpTrackedMaterial(*OtherBase.Material);
				OtherBase.Material.Reset();
			}
			CleanUpTrackedMaterial(*OldBase.Material);
			OldBase.Material.Reset();
		};

		const EShaderPlatform ShaderPlatform = GetCachedShaderPlatform();

		// The completed parents, cached without a FAllowPendingScope: the old one resolves the inherited switch to false, the new one to true.
		OldParent->GetPartial<FMaterialInstanceConstantBuildData>().SetParentEditorOnly(OldBase.Material.Get(), false);
		OldParent->GetPartial<FMaterialInstanceBuildData>().SetStaticSwitchParameterValueEditorOnly(FMaterialParameterInfo(InheritedSwitchName), false);
		OldParent->InitStaticPermutation(EMaterialShaderPrecompileMode::None);
		NewParent->GetPartial<FMaterialInstanceConstantBuildData>().SetParentEditorOnly(NewBase, false);
		NewParent->GetPartial<FMaterialInstanceBuildData>().SetStaticSwitchParameterValueEditorOnly(FMaterialParameterInfo(InheritedSwitchName), true);
		NewParent->InitStaticPermutation(EMaterialShaderPrecompileMode::None);
		for (UMaterialInstanceConstant* CompletedParent : { OldParent.Get(), NewParent.Get() })
		{
			UTEST_TRUE(TEXT("The parent has a static permutation"), CompletedParent->bHasStaticPermutationResource != 0);
			FMaterialResource* CompletedResource = CompletedParent->GetMaterialResource(ShaderPlatform);
			UTEST_NOT_NULL(TEXT("The parent has its own resource"), CompletedResource);
			UTEST_FALSE(TEXT("The parent is not pending"), Tracker.IsPending(*CompletedResource));
			UTEST_NOT_NULL(TEXT("The parent has a shader map"), FinishShaderMap(*CompletedResource));
		}
		bool bNewParentValue = false;
		UTEST_TRUE(TEXT("The new parent resolves the inherited switch"), GetResolvedInheritedSwitch(*NewParent, bNewParentValue));
		UTEST_TRUE(TEXT("The new parent resolves the inherited switch to true"), bNewParentValue);

		// The reparented instance: the child itself, or a middle instance without overrides between the child and its parent.
		UMaterialInstanceConstant* ChildParent = OldParent.Get();
		if (bReparentAncestor)
		{
			Middle.Reset(NewObject<UMaterialInstanceConstant>(GetTransientPackage(), NAME_None, RF_Transient));
			Middle->GetPartial<FMaterialInstanceConstantBuildData>().SetParentEditorOnly(OldParent.Get(), false);
			ChildParent = Middle.Get();
		}
		UMaterialInstanceConstant* const Reparented = bReparentAncestor ? Middle.Get() : Child.Get();
		Child->GetPartial<FMaterialInstanceConstantBuildData>().SetParentEditorOnly(ChildParent, false);
		Child->GetPartial<FMaterialInstanceBuildData>().SetStaticSwitchParameterValueEditorOnly(FMaterialParameterInfo(ChildOwnSwitchName), true);

		bool bOldInheritedValue = true;
		UTEST_TRUE(TEXT("The child resolves the inherited switch through its old chain"), GetResolvedInheritedSwitch(*Child, bOldInheritedValue));
		UTEST_FALSE(TEXT("The child's old chain resolves the inherited switch to false"), bOldInheritedValue);

		// Match InitStaticPermutation's inherited base properties, parents first, before predicting its lookup key, without starting the lookup.
		if (Middle)
		{
			Middle->UpdateOverridableBaseProperties();
		}
		Child->UpdateOverridableBaseProperties();
		const EMaterialQualityLevel::Type ParentQualityLevel = OldParent->GetMaterialResource(ShaderPlatform)->GetQualityLevel();
		FMaterialResource ScratchResource;
		ScratchResource.SetMaterial(OldBase.Material.Get(), Child.Get(), ShaderPlatform, ParentQualityLevel);
		FIoHash ExpectedOldKey;
		const FMaterialShaderMapId ExpectedOldShaderMapId = BuildCurrentShaderMapId(ScratchResource, &ExpectedOldKey);

		FStoredTranslation SeededTranslation;
		if (bSeedOldKey)
		{
			// The same old permutation on another base (a different state id: its shader map cannot serve the tested child from memory),
			// copied under the tested child's old key.
			SeedBase = CreateInheritedSwitchFixture();
			SeedParent.Reset(NewObject<UMaterialInstanceConstant>(GetTransientPackage(), NAME_None, RF_Transient));
			SeedChild.Reset(NewObject<UMaterialInstanceConstant>(GetTransientPackage(), NAME_None, RF_Transient));
			SetUpInheritingChain(*SeedBase.Material, *SeedParent, *SeedChild);
			SeedParent->InitStaticPermutation(EMaterialShaderPrecompileMode::None);
			SeedChild->InitStaticPermutation(EMaterialShaderPrecompileMode::None);
			FMaterialResource* SeedResource = SeedChild->GetMaterialResource(ShaderPlatform);
			UTEST_NOT_NULL(TEXT("The seed child has its own resource"), SeedResource);
			UTEST_FALSE(TEXT("The seed child is not pending"), Tracker.IsPending(*SeedResource));
			UTEST_NOT_NULL(TEXT("The seed child has a shader map"), FinishShaderMap(*SeedResource));

			FIoHash SeedKey;
			const FMaterialShaderMapId SeedShaderMapId = BuildCurrentShaderMapId(*SeedResource, &SeedKey);
			UTEST_FALSE(TEXT("The seed child's shader map id differs from the tested child's"), SeedShaderMapId == ExpectedOldShaderMapId);
			UTEST_TRUE(TEXT("The seed and the tested child have different keys"), SeedKey != ExpectedOldKey);
			FStoredTranslation SeedTranslation;
			UTEST_TRUE(TEXT("The seed translation of the old permutation reached the DDC"), WaitForTranslationInDDC(SeedKey, *SeedResource, SeedTranslation));

			MaterialTranslation::PutMIRTranslationToDDC(ExpectedOldKey, ScratchResource, SeedTranslation.CompilationOutput, SeedTranslation.ShaderStringParameters, SeedTranslation.Environment);
			UTEST_TRUE(TEXT("The seeded translation is readable under the tested child's old key"),
				WaitForTranslationInDDC(ExpectedOldKey, ScratchResource, SeededTranslation));
		}
		else
		{
			FStoredTranslation Unexpected;
			UTEST_FALSE(TEXT("The tested child's old key is genuinely unseeded"), ReadTranslationFromDDC(ExpectedOldKey, ScratchResource, Unexpected));
		}

		// As the child's PostLoad: its cache stays pending on its translation lookup.
		{
			FMaterialAsyncCacheTracker::FAllowPendingScope AllowPending;
			Child->InitStaticPermutation(EMaterialShaderPrecompileMode::None);
		}
		UTEST_TRUE(TEXT("The child has its own static permutation"), Child->bHasStaticPermutationResource != 0);
		FMaterialResource* ChildResource = Child->GetMaterialResource(ShaderPlatform);
		UTEST_NOT_NULL(TEXT("The child has its own resource"), ChildResource);
		UTEST_TRUE(TEXT("The child's resource is pending on its translation lookup"), Tracker.IsPending(*ChildResource));
		UTEST_TRUE(TEXT("The child's pending resource uses the old base"), ChildResource->GetMaterial() == OldBase.Material.Get());

		FIoHash OldKey;
		const FMaterialShaderMapId OldShaderMapId = BuildCurrentShaderMapId(*ChildResource, &OldKey);
		const EMaterialQualityLevel::Type QualityLevel = ChildResource->GetQualityLevel();
		UTEST_TRUE(TEXT("The pending cache began with the expected old shader map id"), OldShaderMapId == ExpectedOldShaderMapId);
		UTEST_TRUE(TEXT("The pending lookup is for the expected old key"), OldKey == ExpectedOldKey);
		UTEST_TRUE(TEXT("The old shader map id uses the old base's identity"), OldShaderMapId.BaseMaterialId == OldBase.Material->StateId);

		FMaterialCompilationOutput ReferenceOld;
		if (!TranslateReference(*this, *OldBase.Material, Child.Get(), ShaderPlatform, QualityLevel, OldShaderMapId, ReferenceOld))
		{
			return false;
		}
		if (bSeedOldKey)
		{
			UTEST_TRUE(TEXT("The seeded translation is the old permutation's"), HaveSameUniforms(SeededTranslation.CompilationOutput, ReferenceOld));
		}

		// Mandatory: nothing (key inspection, reference translation) finished the child's cache before the reparent.
		UTEST_TRUE(TEXT("The child's resource is still pending immediately before the reparent"), Tracker.IsPending(*ChildResource));
		if (bReparentAncestor)
		{
			// As MaterialEditingLibrary's SetMaterialInstanceParent: an update context nothing is added to.
			FMaterialUpdateContext UpdateContext;
			Middle->GetPartial<FMaterialInstanceConstantBuildData>().SetParentEditorOnly(NewParent.Get(), true);
		}
		else
		{
			Child->GetPartial<FMaterialInstanceConstantBuildData>().SetParentEditorOnly(NewParent.Get(), false);
		}

		UTEST_TRUE(TEXT("The reparented instance has the new parent"), Reparented->Parent == NewParent.Get());
		UTEST_TRUE(TEXT("The child's chain ends on the new base"), Child->GetMaterial() == NewBase);
		bool bNewInheritedValue = false;
		UTEST_TRUE(TEXT("The child resolves the inherited switch through its new chain"), GetResolvedInheritedSwitch(*Child, bNewInheritedValue));
		UTEST_TRUE(TEXT("The child's new chain resolves the inherited switch to true"), bNewInheritedValue);

		FMaterialResource* LiveResource = Child->GetMaterialResource(ShaderPlatform);
		UTEST_NOT_NULL(TEXT("The child still has its own resource after the reparent"), LiveResource);
		TestFalse(TEXT("The reparent cancelled the child's pending cache"), Tracker.IsPending(*LiveResource));

		FIoHash NewKey;
		const FMaterialShaderMapId NewShaderMapId = BuildCurrentShaderMapId(*LiveResource, &NewKey);
		TestFalse(TEXT("The reparent changed the child's live shader map id"), NewShaderMapId == OldShaderMapId);
		TestTrue(TEXT("The reparent changed the child's live key"), NewKey != OldKey);
		TestTrue(TEXT("The child's live shader map id uses the new base's identity"), NewShaderMapId.BaseMaterialId == NewBase->StateId);

		// Untracked: leaves the child's cache as the reparent left it.
		FMaterialCompilationOutput ReferenceNew;
		TRefCountPtr<FSharedShaderCompilerEnvironment> ReferenceNewEnvironment;
		if (!TranslateReference(*this, *NewBase, Child.Get(), ShaderPlatform, QualityLevel, NewShaderMapId, ReferenceNew, &ReferenceNewEnvironment))
		{
			return false;
		}
		UTEST_FALSE(TEXT("The inherited switch change translates to different uniform expressions"),
			HaveSameUniforms(ReferenceOld, ReferenceNew));

		// A cancelled lookup finished during the reparent (e.g. by its uniform expression caching) would have left the old shader map.
		if (const FMaterialShaderMap* ReparentShaderMap = LiveResource->GetGameThreadShaderMap())
		{
			TestFalse(TEXT("No shader map under the cancelled shader map id was set during the reparent"), ReparentShaderMap->GetShaderMapId() == OldShaderMapId);
			TestFalse(TEXT("No shader map holding the old permutation's uniform expressions was set during the reparent"),
				HaveSameUniforms(ReparentShaderMap->GetCompilationOutput(), ReferenceOld));
		}

		if (bTickRecovery)
		{
			// As the editor tick: the tracker caches cancelled owners again before publishing.
			Tracker.ProcessReady();
		}
		else
		{
			// As a getter reading the child: it caches the child's cancelled resource again before reading.
			TArray<UTexture*> UsedTextures;
			Child->GetUsedTextures(UsedTextures, TOptional<EMaterialQualityLevel::Type>(), TOptional<EShaderPlatform>());
		}

		FMaterialResource* RecoveredResource = Child->GetMaterialResource(ShaderPlatform);
		UTEST_NOT_NULL(TEXT("The child still has its own resource after recovery"), RecoveredResource);
		TestFalse(TEXT("Recovery left nothing pending for the child"), Tracker.IsPending(*RecoveredResource));
		TestTrue(TEXT("The child's recovered resource uses the new base"), RecoveredResource->GetMaterial() == NewBase);
		const FMaterialShaderMap* RecoveredShaderMap = FinishShaderMap(*RecoveredResource);
		TestNotNull(TEXT("The child has a shader map after recovery"), RecoveredShaderMap);
		if (RecoveredShaderMap)
		{
			const FMaterialShaderMapId RecoveredShaderMapId = RecoveredShaderMap->GetShaderMapId();
			TestTrue(TEXT("The child's recovered shader map uses its new shader map id"), RecoveredShaderMapId == NewShaderMapId);
			TestFalse(TEXT("The child's recovered shader map does not use the cancelled shader map id"), RecoveredShaderMapId == OldShaderMapId);
			TestTrue(TEXT("The child's recovered shader map uses the new base's current identity"), RecoveredShaderMapId.BaseMaterialId == NewBase->StateId);
			TestTrue(TEXT("The child's recovered shader map holds the new permutation's uniform expressions"),
				HaveSameUniforms(RecoveredShaderMap->GetCompilationOutput(), ReferenceNew));
			TestFalse(TEXT("The child's recovered shader map does not hold the old permutation's uniform expressions"),
				HaveSameUniforms(RecoveredShaderMap->GetCompilationOutput(), ReferenceOld));
		}

		// Drain all writes before checking the old key: observing the new key alone does not rule out a delayed old-key Put.
		UE::DerivedData::GetCache().WaitForIdle();
		FStoredTranslation OldTranslation;
		const bool bOldKeyHit = ReadTranslationFromDDC(OldKey, *RecoveredResource, OldTranslation);
		if (bSeedOldKey)
		{
			TestTrue(TEXT("The seeded translation is still under the cancelled key"), bOldKeyHit);
			TestTrue(TEXT("The cancelled key still holds the old permutation's translation"),
				bOldKeyHit && HaveSameUniforms(OldTranslation.CompilationOutput, ReferenceOld));
		}
		else
		{
			TestFalse(TEXT("Nothing was stored under the cancelled key"), bOldKeyHit);
			if (bOldKeyHit)
			{
				TestFalse(TEXT("The cancelled key does not hold the new permutation's translation"),
					HaveSameUniforms(OldTranslation.CompilationOutput, ReferenceNew));
			}
		}

		FStoredTranslation RenewedTranslation;
		const bool bNewKeyHit = WaitForTranslationInDDC(NewKey, *RecoveredResource, RenewedTranslation);
		TestTrue(TEXT("The new permutation's translation is stored under the new key"), bNewKeyHit);
		TestTrue(TEXT("The new key holds the new permutation's translation"),
			bNewKeyHit && HaveSameUniforms(RenewedTranslation.CompilationOutput, ReferenceNew));
		if (bNewKeyHit)
		{
			TestStoredTranslationMatches(*this, TEXT("The new key's translation is the new permutation's"), RenewedTranslation, ShaderPlatform, ReferenceNew, *ReferenceNewEnvironment);
		}

		TArray<UMaterialInterface*> Interfaces = { Child.Get(), OldParent.Get(), NewParent.Get(), OldBase.Material.Get() };
		if (Middle)
		{
			Interfaces.Add(Middle.Get());
		}
		if (OtherBase.Material)
		{
			Interfaces.Add(OtherBase.Material.Get());
		}
		TestTrue(TEXT("The fixture has no unfinished tracked state"), DrainTracker(Interfaces));
		return true;
	};

	// The return values only report fatal fixture failures; non-fatal checks are recorded on the test.
	bool bAllRan = true;
	for (const bool bCrossBase : { false, true })
	{
		for (const bool bSeedOldKey : { false, true })
		{
			for (const bool bTickRecovery : { false, true })
			{
				bAllRan &= RunVariant(false, bCrossBase, bSeedOldKey, bTickRecovery);
			}
		}
	}

	// The ancestor reparent covers each base, old key and recovery route once, without the full product.
	bAllRan &= RunVariant(true, false, false, false);
	bAllRan &= RunVariant(true, false, true, true);
	bAllRan &= RunVariant(true, true, false, true);
	bAllRan &= RunVariant(true, true, true, false);
	return bAllRan;
}

namespace MaterialAsyncCacheRecoveryTests
{
	/** The production warning of a rejected cache attempt, see FMaterial::ValidateCacheAttempt. */
	static const TCHAR* const StaleAttemptRejectionPrefix = TEXT("Rejected stale material cache attempt for");

	/** The number of rejected cache attempts the running test has recorded so far. An unexpected warning does not fail a test by itself. */
	static int32 CountStaleAttemptRejections(const FAutomationTestExecutionInfo& ExecutionInfo)
	{
		int32 Count = 0;
		for (const FAutomationExecutionEntry& Entry : ExecutionInfo.GetEntries())
		{
			if (Entry.Event.Type == EAutomationEventType::Warning && Entry.Event.Message.Contains(StaleAttemptRejectionPrefix))
			{
				++Count;
			}
		}
		return Count;
	}

	/** How a raw change is expected to affect the shader map id of the attempt, which the guard must not depend on. */
	enum class EKeyChange : uint8
	{
		/** The change is in the key: the attempt would be cached under an obsolete id. */
		Changes,
		/** The change is not in the key (yet): only an independent check can see it. */
		Unchanged,
	};

	/**
	 * Checks the independent guard against one raw change of the inputs of Resource, made without any cancellation hook: an attempt
	 * captured now is valid, invalid after Mutate (with a reason containing ExpectedReason when not null), and valid again after Restore.
	 * Evaluating the guard must not finish a pending resource. Restore always runs before returning, so the resource is never finished
	 * while its inputs differ from the captured ones and the production guard of its own attempt cannot fire during cleanup.
	 * AfterMutate runs while the change is in place, for oracles proving it matters. BuildId builds the resource's own key.
	 */
	static void TestGuardDetectsRawChange(FAutomationTestBase& Test, const FString& Variant, FMaterialResource& Resource, const TCHAR* ExpectedReason,
		EKeyChange KeyChange, TFunctionRef<void()> Mutate, TFunctionRef<void()> Restore, TFunctionRef<void()> AfterMutate,
		TFunctionRef<FMaterialShaderMapId()> BuildId)
	{
		FMaterialAsyncCacheTracker& Tracker = FMaterialAsyncCacheTracker::Get();
		const bool bWasPending = Tracker.IsPending(Resource);
		const FMaterialShaderMapId CapturedShaderMapId = BuildId();
		const FMaterialCacheAttemptValidation Validation(Resource, CapturedShaderMapId);

		FString Reason;
		if (!Test.TestTrue(Variant + TEXT(": an attempt captured on unchanged inputs is valid"), Validation.IsValid(Resource, Reason)))
		{
			Test.AddInfo(FString::Printf(TEXT("%s: unexpected reason: %s"), *Variant, *Reason));
			return;
		}

		bool bRestored = false;
		ON_SCOPE_EXIT
		{
			if (!bRestored)
			{
				Restore();
			}
		};
		Mutate();

		const bool bPendingAfterChange = Tracker.IsPending(Resource);
		if (bWasPending && !bPendingAfterChange)
		{
			// The guard is still checked: it must not rely on the hooks, whatever they cover.
			Test.AddInfo(FString::Printf(TEXT("%s: a cancellation hook now handles this raw change."), *Variant));
		}

		const FMaterialShaderMapId ChangedShaderMapId = BuildId();
		if (KeyChange == EKeyChange::Changes)
		{
			Test.TestFalse(Variant + TEXT(": the raw change is in the shader map id"), ChangedShaderMapId == CapturedShaderMapId);
		}
		else
		{
			Test.TestTrue(Variant + TEXT(": the raw change is not in the shader map id, so only an independent check sees it"), ChangedShaderMapId == CapturedShaderMapId);
		}
		AfterMutate();

		const bool bValid = Validation.IsValid(Resource, Reason);
		Test.TestFalse(Variant + TEXT(": the guard rejects the attempt after the raw change"), bValid);
		if (!bValid)
		{
			Test.TestFalse(Variant + TEXT(": the rejection has a reason"), Reason.IsEmpty());
			if (ExpectedReason)
			{
				Test.TestTrue(FString::Printf(TEXT("%s: the reason ('%s') names the change ('%s')"), *Variant, *Reason, ExpectedReason), Reason.Contains(ExpectedReason));
			}
		}
		if (bPendingAfterChange)
		{
			Test.TestTrue(Variant + TEXT(": evaluating the guard left the resource pending"), Tracker.IsPending(Resource));
		}

		Restore();
		bRestored = true;
		Test.TestTrue(Variant + TEXT(": the attempt is valid again once the inputs are restored"), Validation.IsValid(Resource, Reason));
		Test.TestTrue(Variant + TEXT(": the restored inputs have the captured shader map id"), BuildId() == CapturedShaderMapId);
	}

	/** As above, for an FMaterialResource keyed canonically, inspected through an untracked probe so a pending resource is never finished. */
	static void TestGuardDetectsRawChange(FAutomationTestBase& Test, const FString& Variant, FMaterialResource& Resource, const TCHAR* ExpectedReason,
		EKeyChange KeyChange, TFunctionRef<void()> Mutate, TFunctionRef<void()> Restore, TFunctionRef<void()> AfterMutate)
	{
		TestGuardDetectsRawChange(Test, Variant, Resource, ExpectedReason, KeyChange, Mutate, Restore, AfterMutate,
			[&Resource]() { return BuildCurrentShaderMapId(Resource); });
	}

	/** Flips the value of the overridden static switch Name in Parameters. Returns false when Parameters does not override it. */
	static bool FlipStaticSwitch(FStaticParameterSet& Parameters, FName Name)
	{
		FStaticSwitchParameter* Switch = Parameters.StaticSwitchParameters.FindByPredicate([Name](const FStaticSwitchParameter& Parameter)
		{
			return Parameter.ParameterInfo.Name == Name;
		});
		if (!Switch || !Switch->bOverride)
		{
			return false;
		}
		Switch->Value = !Switch->Value;
		return true;
	}

	/** Sets the static parameters of Instance without any notification, as SetPermutationParameters does. */
	static void SetPermutationParametersRaw(UMaterialInstance& Instance, const FStaticParameterSet& Parameters)
	{
		FMaterialInstanceBasePropertyOverrides Overrides = Instance.BasePropertyOverrides;
		Instance.SetPermutationParameters(Parameters, Overrides);
	}

	static const FName CollectionScalarName(TEXT("MaterialAsyncCacheCollectionScalar"));

	/**
	 * A MIR material whose emissive output reads a scalar of the Ancestor parameter collection through Derived, a collection whose Base is
	 * Ancestor: the shader map id holds Derived's state id only, while the parameter's layout comes from Ancestor. OtherDerived is a second
	 * derived collection with the same layout. Only the material caches, nothing here.
	 */
	struct FCollectionFixture
	{
		TStrongObjectPtr<UMaterialParameterCollection> Ancestor;
		TStrongObjectPtr<UMaterialParameterCollection> Derived;
		TStrongObjectPtr<UMaterialParameterCollection> OtherDerived;
		TStrongObjectPtr<UMaterial> Material;
		UMaterialExpressionCollectionParameter* Parameter = nullptr;

		void CleanUp()
		{
			if (Material)
			{
				CleanUpTrackedMaterial(*Material);
				Material.Reset();
			}
			for (TStrongObjectPtr<UMaterialParameterCollection>* Collection : { &OtherDerived, &Derived, &Ancestor })
			{
				if (*Collection)
				{
					(*Collection)->MarkAsGarbage();
					Collection->Reset();
				}
			}
		}
	};

	static UMaterialParameterCollection* CreateDerivedCollection(UMaterialParameterCollection& Ancestor)
	{
		FObjectProperty* BaseProperty = FindFProperty<FObjectProperty>(UMaterialParameterCollection::StaticClass(),
			UMaterialParameterCollection::GetBaseParameterCollectionMemberName());
		if (!BaseProperty)
		{
			return nullptr;
		}
		UMaterialParameterCollection* Derived = NewObject<UMaterialParameterCollection>(GetTransientPackage(), NAME_None, RF_Transient);
		// Records the empty layout first, so PostEditChange sees the inherited storage as a layout change and creates the uniform buffer struct.
		Derived->PreEditChange(nullptr);
		BaseProperty->SetObjectPropertyValue_InContainer(Derived, &Ancestor);
		Derived->PostEditChange();
		return Derived->GetBaseParameterCollection() == &Ancestor ? Derived : nullptr;
	}

	static bool CreateCollectionFixture(FAutomationTestBase& Test, FCollectionFixture& Fixture)
	{
		Fixture.Ancestor.Reset(NewObject<UMaterialParameterCollection>(GetTransientPackage(), NAME_None, RF_Transient));
		Fixture.Ancestor->PreEditChange(nullptr);
		FCollectionScalarParameter& Scalar = Fixture.Ancestor->ScalarParameters.AddDefaulted_GetRef();
		Scalar.ParameterName = CollectionScalarName;
		Scalar.DefaultValue = 0.5f;
		Fixture.Ancestor->PostEditChange();

		// Created after the ancestor's layout is final: its PostEditChange updates the derived collections already loaded.
		Fixture.Derived.Reset(CreateDerivedCollection(*Fixture.Ancestor));
		Fixture.OtherDerived.Reset(CreateDerivedCollection(*Fixture.Ancestor));
		if (!Fixture.Derived || !Fixture.OtherDerived)
		{
			Test.AddError(TEXT("The derived parameter collections could not be created."));
			return false;
		}

		Fixture.Material.Reset(CreateMirMaterial());
		Fixture.Parameter = AddExpression<UMaterialExpressionCollectionParameter>(*Fixture.Material);
		Fixture.Parameter->Collection = Fixture.Derived.Get();
		Fixture.Parameter->ParameterName = CollectionScalarName;
		Fixture.Parameter->ParameterId = Fixture.Ancestor->ScalarParameters[0].Id;
		Fixture.Material->GetEditorOnlyData()->EmissiveColor.Connect(0, Fixture.Parameter);
		Fixture.Material->UpdateCachedExpressionData();
		return true;
	}
}

// The independent cache-attempt guard (FMaterialCacheAttemptValidation) against raw static parameter changes that bypass every
// cancellation hook: SetPermutationParameters of the instance itself, and of a parent whose static switch it inherits. Checked on a completed
// attempt and on one pending after load, where the tracker must still report it pending (no hook cancelled it) and the guard alone must
// see the change. Controls: an unchanged attempt, an identical rewrite of the parameters and restored parameters are all valid. Nothing
// ever finishes the resource while the change is in place, so this never reaches the production check.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialCacheAttemptStaticParametersTest,
	"System.Engine.Materials.AsyncCacheRecovery.AttemptValidation.RawStaticParameterChangesInvalidateAttempt",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialCacheAttemptStaticParametersTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAsyncCacheRecoveryTests;
	// The tracked paths only run with the feature on: keep it on whatever the configured value.
	const TGuardConsoleVariable<bool> AsyncTranslationOnLoad(TEXT("r.Material.AsyncTranslationOnLoad"), true);

	FMaterialAsyncCacheTracker& Tracker = FMaterialAsyncCacheTracker::Get();

	auto RunVariant = [this, &Tracker](bool bInheritedChange, bool bPending) -> bool
	{
		const FString Variant = FString::Printf(TEXT("%s, %s attempt"),
			bInheritedChange ? TEXT("parent's inherited switch") : TEXT("instance's own switch"), bPending ? TEXT("pending") : TEXT("completed"));
		AddInfo(FString::Printf(TEXT("Variant: %s."), *Variant));

		FInheritedSwitchFixture Base = CreateInheritedSwitchFixture();
		FString SkipReason;
		if (!bPending && !FApp::CanEverRender())
		{
			SkipReason = TEXT("this process cannot render");
		}
		if (!SkipReason.IsEmpty() || (bPending && !CanLeaveCachePending(*Base.Material, SkipReason)))
		{
			AddInfo(FString::Printf(TEXT("Skipped (%s): %s."), *Variant, *SkipReason));
			CleanUpTrackedMaterial(*Base.Material);
			return true;
		}

		TStrongObjectPtr<UMaterialInstanceConstant> Parent(NewObject<UMaterialInstanceConstant>(GetTransientPackage(), NAME_None, RF_Transient));
		TStrongObjectPtr<UMaterialInstanceConstant> Child(NewObject<UMaterialInstanceConstant>(GetTransientPackage(), NAME_None, RF_Transient));
		ON_SCOPE_EXIT
		{
			CleanUpTrackedInstance(*Child);
			Child.Reset();
			CleanUpTrackedInstance(*Parent);
			Parent.Reset();
			CleanUpTrackedMaterial(*Base.Material);
			Base.Material.Reset();
		};

		const EShaderPlatform ShaderPlatform = GetCachedShaderPlatform();
		SetUpInheritingChain(*Base.Material, *Parent, *Child);
		Parent->InitStaticPermutation(EMaterialShaderPrecompileMode::None);
		if (bPending)
		{
			FMaterialAsyncCacheTracker::FAllowPendingScope AllowPending;
			Child->InitStaticPermutation(EMaterialShaderPrecompileMode::None);
		}
		else
		{
			Child->InitStaticPermutation(EMaterialShaderPrecompileMode::None);
		}
		UTEST_TRUE(TEXT("The child has its own static permutation"), Child->bHasStaticPermutationResource != 0);
		FMaterialResource* Resource = Child->GetMaterialResource(ShaderPlatform);
		UTEST_NOT_NULL(TEXT("The child has its own resource"), Resource);
		UTEST_EQUAL(TEXT("The child's resource is pending exactly when the variant asks for it"), Tracker.IsPending(*Resource), bPending);

		UMaterialInstanceConstant& Target = bInheritedChange ? *Parent : *Child;
		const FStaticParameterSet Original = Target.GetStaticParameters();
		FStaticParameterSet Changed = Original;
		UTEST_TRUE(TEXT("The changed instance overrides the switch"), FlipStaticSwitch(Changed, bInheritedChange ? InheritedSwitchName : ChildOwnSwitchName));

		// Unchanged control: the guard compares inputs, not calls. A raw rewrite with identical parameters keeps the attempt valid.
		{
			const FMaterialCacheAttemptValidation Validation(*Resource, BuildCurrentShaderMapId(*Resource));
			SetPermutationParametersRaw(Target, Original);
			FString Reason;
			TestTrue(Variant + TEXT(": rewriting identical static parameters keeps the attempt valid"), Validation.IsValid(*Resource, Reason));
		}

		TestGuardDetectsRawChange(*this, Variant, *Resource, TEXT("static parameters"), EKeyChange::Changes,
			[&Target, &Changed]() { SetPermutationParametersRaw(Target, Changed); },
			[&Target, &Original]() { SetPermutationParametersRaw(Target, Original); },
			[]() {});
		return true;
	};

	bool bAllRan = true;
	for (const bool bPending : { false, true })
	{
		bAllRan &= RunVariant(false, bPending);
		bAllRan &= RunVariant(true, bPending);
	}
	return bAllRan;
}

// The independent cache-attempt guard against raw reparenting (assigning Parent, which notifies nothing) of a static permutation instance
// or of an ancestor it inherits through, to a parent resolving its inherited static switch differently, on the same base or on another one.
// Completed and pending attempts, as above; the attempt must be valid again once the original parent is restored.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialCacheAttemptReparentTest,
	"System.Engine.Materials.AsyncCacheRecovery.AttemptValidation.RawReparentInvalidatesAttempt",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialCacheAttemptReparentTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAsyncCacheRecoveryTests;
	// The tracked paths only run with the feature on: keep it on whatever the configured value.
	const TGuardConsoleVariable<bool> AsyncTranslationOnLoad(TEXT("r.Material.AsyncTranslationOnLoad"), true);

	FMaterialAsyncCacheTracker& Tracker = FMaterialAsyncCacheTracker::Get();

	auto RunVariant = [this, &Tracker](bool bReparentAncestor, bool bCrossBase, bool bPending) -> bool
	{
		const FString Variant = FString::Printf(TEXT("%s, %s, %s attempt"),
			bReparentAncestor ? TEXT("ancestor reparent") : TEXT("instance reparent"), bCrossBase ? TEXT("cross-base") : TEXT("same-base"),
			bPending ? TEXT("pending") : TEXT("completed"));
		AddInfo(FString::Printf(TEXT("Variant: %s."), *Variant));

		FInheritedSwitchFixture OldBase = CreateInheritedSwitchFixture();
		FString SkipReason;
		if (!bPending && !FApp::CanEverRender())
		{
			SkipReason = TEXT("this process cannot render");
		}
		if (!SkipReason.IsEmpty() || (bPending && !CanLeaveCachePending(*OldBase.Material, SkipReason)))
		{
			AddInfo(FString::Printf(TEXT("Skipped (%s): %s."), *Variant, *SkipReason));
			CleanUpTrackedMaterial(*OldBase.Material);
			return true;
		}
		FInheritedSwitchFixture OtherBase;
		if (bCrossBase)
		{
			OtherBase = CreateInheritedSwitchFixture();
		}
		UMaterial* NewBase = bCrossBase ? OtherBase.Material.Get() : OldBase.Material.Get();

		TStrongObjectPtr<UMaterialInstanceConstant> OldParent(NewObject<UMaterialInstanceConstant>(GetTransientPackage(), NAME_None, RF_Transient));
		TStrongObjectPtr<UMaterialInstanceConstant> NewParent(NewObject<UMaterialInstanceConstant>(GetTransientPackage(), NAME_None, RF_Transient));
		TStrongObjectPtr<UMaterialInstanceConstant> Middle;
		TStrongObjectPtr<UMaterialInstanceConstant> Child(NewObject<UMaterialInstanceConstant>(GetTransientPackage(), NAME_None, RF_Transient));
		ON_SCOPE_EXIT
		{
			CleanUpTrackedInstance(*Child);
			Child.Reset();
			if (Middle)
			{
				CleanUpTrackedInstance(*Middle);
				Middle.Reset();
			}
			CleanUpTrackedInstance(*NewParent);
			NewParent.Reset();
			CleanUpTrackedInstance(*OldParent);
			OldParent.Reset();
			if (OtherBase.Material)
			{
				CleanUpTrackedMaterial(*OtherBase.Material);
				OtherBase.Material.Reset();
			}
			CleanUpTrackedMaterial(*OldBase.Material);
			OldBase.Material.Reset();
		};

		const EShaderPlatform ShaderPlatform = GetCachedShaderPlatform();
		OldParent->GetPartial<FMaterialInstanceConstantBuildData>().SetParentEditorOnly(OldBase.Material.Get(), false);
		OldParent->GetPartial<FMaterialInstanceBuildData>().SetStaticSwitchParameterValueEditorOnly(FMaterialParameterInfo(InheritedSwitchName), false);
		OldParent->InitStaticPermutation(EMaterialShaderPrecompileMode::None);
		NewParent->GetPartial<FMaterialInstanceConstantBuildData>().SetParentEditorOnly(NewBase, false);
		NewParent->GetPartial<FMaterialInstanceBuildData>().SetStaticSwitchParameterValueEditorOnly(FMaterialParameterInfo(InheritedSwitchName), true);
		NewParent->InitStaticPermutation(EMaterialShaderPrecompileMode::None);

		UMaterialInstanceConstant* ChildParent = OldParent.Get();
		if (bReparentAncestor)
		{
			Middle.Reset(NewObject<UMaterialInstanceConstant>(GetTransientPackage(), NAME_None, RF_Transient));
			Middle->GetPartial<FMaterialInstanceConstantBuildData>().SetParentEditorOnly(OldParent.Get(), false);
			ChildParent = Middle.Get();
		}
		UMaterialInstanceConstant* const Reparented = bReparentAncestor ? Middle.Get() : Child.Get();
		UMaterialInterface* const ReparentedOldParent = bReparentAncestor ? OldParent.Get() : ChildParent;
		Child->GetPartial<FMaterialInstanceConstantBuildData>().SetParentEditorOnly(ChildParent, false);
		Child->GetPartial<FMaterialInstanceBuildData>().SetStaticSwitchParameterValueEditorOnly(FMaterialParameterInfo(ChildOwnSwitchName), true);
		if (bPending)
		{
			FMaterialAsyncCacheTracker::FAllowPendingScope AllowPending;
			Child->InitStaticPermutation(EMaterialShaderPrecompileMode::None);
		}
		else
		{
			Child->InitStaticPermutation(EMaterialShaderPrecompileMode::None);
		}
		UTEST_TRUE(TEXT("The child has its own static permutation"), Child->bHasStaticPermutationResource != 0);
		FMaterialResource* Resource = Child->GetMaterialResource(ShaderPlatform);
		UTEST_NOT_NULL(TEXT("The child has its own resource"), Resource);
		UTEST_EQUAL(TEXT("The child's resource is pending exactly when the variant asks for it"), Tracker.IsPending(*Resource), bPending);

		// A cross-base change is reported as a base identity change, which the guard checks before the parent chain.
		TestGuardDetectsRawChange(*this, Variant, *Resource, bCrossBase ? TEXT("base material") : TEXT("parent chain"), EKeyChange::Changes,
			[Reparented, &NewParent]() { Reparented->Parent = NewParent.Get(); },
			[Reparented, ReparentedOldParent]() { Reparented->Parent = ReparentedOldParent; },
			[this, &Variant, &Child, NewBase]() { TestTrue(Variant + TEXT(": the child's chain ends on the new base"), Child->GetMaterial() == NewBase); });
		return true;
	};

	bool bAllRan = true;
	for (const bool bPending : { false, true })
	{
		for (const bool bCrossBase : { false, true })
		{
			bAllRan &= RunVariant(false, bCrossBase, bPending);
			bAllRan &= RunVariant(true, bCrossBase, bPending);
		}
	}
	return bAllRan;
}

namespace MaterialAsyncCacheRecoveryTests
{
	enum class ECollectionChange : uint8
	{
		/** The derived collection's state id is renewed, as UpdateOverrides does after its base's layout changes, without Modify on it. */
		DerivedStateId,
		/** The ancestor's layout changes (a scalar inserted before the read one) and its state id is renewed, without updating the derived one. */
		AncestorLayout,
		/** The expression reads another derived collection with the same layout. */
		ReferenceSwap,
	};

	static const TCHAR* LexToString(ECollectionChange Change)
	{
		switch (Change)
		{
		case ECollectionChange::DerivedStateId:
			return TEXT("derived collection state id renewed");
		case ECollectionChange::AncestorLayout:
			return TEXT("ancestor collection layout changed");
		default:
			return TEXT("collection reference swapped");
		}
	}
}

// The independent cache-attempt guard against raw parameter collection changes that bypass every cancellation hook, on a material reading a
// collection derived from another one. None of these changes is in the material's cached shader map id until the material's cached data is
// rebuilt, so only a check of the live collections can see them. The ancestor layout variant also proves the change matters: the generated
// code differs while the shader map id does not. Completed and pending attempts, restored inputs valid again.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialCacheAttemptCollectionTest,
	"System.Engine.Materials.AsyncCacheRecovery.AttemptValidation.RawDerivedCollectionChangesInvalidateAttempt",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialCacheAttemptCollectionTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAsyncCacheRecoveryTests;
	// The tracked paths only run with the feature on: keep it on whatever the configured value.
	const TGuardConsoleVariable<bool> AsyncTranslationOnLoad(TEXT("r.Material.AsyncTranslationOnLoad"), true);
	// Only recorded references name the changed collection in the rejection reason.
	const TGuardConsoleVariable<bool> RecordReferences(TEXT("r.Material.AsyncCacheValidation.RecordReferences"), true);

	FMaterialAsyncCacheTracker& Tracker = FMaterialAsyncCacheTracker::Get();

	auto RunVariant = [this, &Tracker](ECollectionChange Change, bool bPending) -> bool
	{
		const FString Variant = FString::Printf(TEXT("%s, %s attempt"), LexToString(Change), bPending ? TEXT("pending") : TEXT("completed"));
		AddInfo(FString::Printf(TEXT("Variant: %s."), *Variant));

		FCollectionFixture Fixture;
		ON_SCOPE_EXIT
		{
			Fixture.CleanUp();
		};
		if (!CreateCollectionFixture(*this, Fixture))
		{
			return false;
		}
		UMaterial& Material = *Fixture.Material;
		FString SkipReason;
		if (!bPending && !FApp::CanEverRender())
		{
			SkipReason = TEXT("this process cannot render");
		}
		if (!SkipReason.IsEmpty() || (bPending && !CanLeaveCachePending(Material, SkipReason)))
		{
			AddInfo(FString::Printf(TEXT("Skipped (%s): %s."), *Variant, *SkipReason));
			return true;
		}

		const EShaderPlatform ShaderPlatform = GetCachedShaderPlatform();
		if (bPending)
		{
			BeginPendingCache(Material);
		}
		else
		{
			Material.ForceRecompileForRendering(EMaterialShaderPrecompileMode::None);
		}
		FMaterialResource* Resource = Material.GetMaterialResource(ShaderPlatform);
		UTEST_NOT_NULL(TEXT("The material has a resource"), Resource);
		UTEST_EQUAL(TEXT("The material's resource is pending exactly when the variant asks for it"), Tracker.IsPending(*Resource), bPending);
		UTEST_TRUE(TEXT("The shader map id holds the derived collection's state id"),
			BuildCurrentShaderMapId(*Resource).ReferencedParameterCollections.Contains(Fixture.Derived->StateId));

		UMaterialParameterCollection& Ancestor = *Fixture.Ancestor;
		UMaterialParameterCollection& Derived = *Fixture.Derived;
		const FGuid AncestorStateId = Ancestor.StateId;
		const FGuid DerivedStateId = Derived.StateId;

		// Oracle for the ancestor layout change: the code the material translates to now, under the captured id.
		FString OriginalCode;
		const bool bCanTranslate = Material.IsUsingNewHLSLGenerator();
		if (Change == ECollectionChange::AncestorLayout && bCanTranslate)
		{
			FMaterialCompilationOutput Output;
			TRefCountPtr<FSharedShaderCompilerEnvironment> Environment;
			if (!TranslateReference(*this, Material, nullptr, ShaderPlatform, Resource->GetQualityLevel(), BuildCurrentShaderMapId(*Resource), Output, &Environment))
			{
				return false;
			}
			OriginalCode = GetReferenceCode(*Environment).MaterialCode;
		}

		switch (Change)
		{
		case ECollectionChange::DerivedStateId:
			TestGuardDetectsRawChange(*this, Variant, *Resource, TEXT("collection"), EKeyChange::Unchanged,
				[&Derived]() { Derived.StateId = FGuid::NewGuid(); },
				[&Derived, DerivedStateId]() { Derived.StateId = DerivedStateId; },
				[]() {});
			break;
		case ECollectionChange::AncestorLayout:
			// No reason is required: the guard may report the ancestor through its inventory or its derived collection.
			TestGuardDetectsRawChange(*this, Variant, *Resource, nullptr, EKeyChange::Unchanged,
				[&Ancestor]()
				{
					FCollectionScalarParameter Inserted;
					Inserted.ParameterName = TEXT("MaterialAsyncCacheCollectionInserted");
					Ancestor.ScalarParameters.Insert(Inserted, 0);
					Ancestor.StateId = FGuid::NewGuid();
				},
				[&Ancestor, AncestorStateId]()
				{
					Ancestor.ScalarParameters.RemoveAt(0);
					Ancestor.StateId = AncestorStateId;
				},
				[this, &Variant, &Material, Resource, ShaderPlatform, bCanTranslate, &OriginalCode]()
				{
					if (!bCanTranslate)
					{
						return;
					}
					FMaterialCompilationOutput Output;
					TRefCountPtr<FSharedShaderCompilerEnvironment> Environment;
					if (TranslateReference(*this, Material, nullptr, ShaderPlatform, Resource->GetQualityLevel(), BuildCurrentShaderMapId(*Resource), Output, &Environment))
					{
						// Reported only: whether the derived collection's stale inherited storage or the ancestor's layout is translated is not
						// what this test pins. The guard must reject either way.
						AddInfo(FString::Printf(TEXT("%s: the generated code %s under an unchanged shader map id."), *Variant,
							GetReferenceCode(*Environment).MaterialCode == OriginalCode ? TEXT("is unchanged") : TEXT("changes")));
					}
				});
			break;
		case ECollectionChange::ReferenceSwap:
			TestGuardDetectsRawChange(*this, Variant, *Resource, TEXT("collection"), EKeyChange::Unchanged,
				[&Fixture]() { Fixture.Parameter->Collection = Fixture.OtherDerived.Get(); },
				[&Fixture]() { Fixture.Parameter->Collection = Fixture.Derived.Get(); },
				[]() {});
			break;
		}
		return true;
	};

	bool bAllRan = true;
	for (const bool bPending : { false, true })
	{
		for (const ECollectionChange Change : { ECollectionChange::DerivedStateId, ECollectionChange::AncestorLayout, ECollectionChange::ReferenceSwap })
		{
			bAllRan &= RunVariant(Change, bPending);
		}
	}
	return bAllRan;
}

namespace MaterialAsyncCacheRecoveryTests
{
	/**
	 * A custom resource with its own key contract, as node previews: its own material id instead of the base material's state id, and the
	 * generic FMaterial key, without the cached function and collection ids FMaterialResource adds.
	 */
	class FCustomKeyMaterialResource : public FMaterialResource
	{
	public:
		FGuid MaterialId = FGuid::NewGuid();

		virtual FGuid GetMaterialId() const override
		{
			return MaterialId;
		}

		virtual bool HasMaterialSourceDependenciesInKey() const override
		{
			return false;
		}

	protected:
		virtual void BuildShaderMapIdOverride(const FBuildShaderMapIdArgs& Args) const override
		{
			FMaterial::BuildShaderMapIdOverride(Args);
		}
	};
}

// The guard's key contract for a custom resource (FCustomKeyMaterialResource, as node previews): its valid key, with its own material id and
// no dependency ids although the graph reads a parameter collection, is accepted unchanged, while its live source is still guarded: a base
// state id change, a collection reference swap, and a change of its own key identity are rejected. Controls: the canonical FMaterialResource contract rejects the same stripped key, and a custom key that already differs from the
// resource's identity is rejected at capture. Only probe resources, nothing caches or finishes here.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialCacheAttemptCustomKeyResourceTest,
	"System.Engine.Materials.AsyncCacheRecovery.AttemptValidation.CustomKeyResourceAcceptedAndStillGuarded",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialCacheAttemptCustomKeyResourceTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAsyncCacheRecoveryTests;
	// Only recorded references name the changed collection in the rejection reason.
	const TGuardConsoleVariable<bool> RecordReferences(TEXT("r.Material.AsyncCacheValidation.RecordReferences"), true);

	FCollectionFixture Fixture;
	ON_SCOPE_EXIT
	{
		Fixture.CleanUp();
	};
	if (!CreateCollectionFixture(*this, Fixture))
	{
		return false;
	}
	UMaterial& Material = *Fixture.Material;
	// A material has no resources in a process that cannot render.
	if (!FApp::CanEverRender())
	{
		AddInfo(TEXT("Skipped: this process cannot render."));
		return true;
	}
	Material.ForceRecompileForRendering(EMaterialShaderPrecompileMode::None);
	const EShaderPlatform ShaderPlatform = GetCachedShaderPlatform();
	FMaterialResource* OwnerResource = Material.GetMaterialResource(ShaderPlatform);
	UTEST_NOT_NULL(TEXT("The material has a resource"), OwnerResource);
	const EMaterialQualityLevel::Type QualityLevel = OwnerResource->GetQualityLevel();

	FCustomKeyMaterialResource Custom;
	Custom.SetMaterial(&Material, nullptr, ShaderPlatform, QualityLevel);
	FMaterialShaderMapId CustomId;
	Custom.BuildShaderMapId(CustomId, nullptr);
	UTEST_TRUE(TEXT("The custom key uses the resource's own material id"), CustomId.BaseMaterialId == Custom.MaterialId);
	UTEST_TRUE(TEXT("The custom key does not use the base material's state id"), CustomId.BaseMaterialId != Material.StateId);
	UTEST_TRUE(TEXT("The custom key holds no function ids"), CustomId.ReferencedFunctions.IsEmpty());
	UTEST_TRUE(TEXT("The custom key holds no collection ids although the graph reads one"), CustomId.ReferencedParameterCollections.IsEmpty());

	// Canonical contract control: the same stripped dependencies are rejected for FMaterialResource.
	{
		FMaterialResource Canonical;
		Canonical.SetMaterial(&Material, nullptr, ShaderPlatform, QualityLevel);
		FMaterialShaderMapId StrippedId;
		Canonical.BuildShaderMapId(StrippedId, nullptr);
		UTEST_TRUE(TEXT("The canonical key holds the derived collection's id"), StrippedId.ReferencedParameterCollections.Contains(Fixture.Derived->StateId));
		{
			const FMaterialCacheAttemptValidation Validation(Canonical, StrippedId);
			FString Reason;
			TestTrue(TEXT("The canonical resource's complete key is accepted"), Validation.IsValid(Canonical, Reason));
		}
		StrippedId.ReferencedParameterCollections.Reset();
		const FMaterialCacheAttemptValidation Validation(Canonical, StrippedId);
		FString Reason;
		TestFalse(TEXT("The canonical contract rejects a key missing the live collection id"), Validation.IsValid(Canonical, Reason));
	}

	// A custom key that already differs from the resource's identity is rejected at capture.
	{
		FMaterialShaderMapId MismatchedId = CustomId;
		MismatchedId.BaseMaterialId = FGuid::NewGuid();
		const FMaterialCacheAttemptValidation Validation(Custom, MismatchedId);
		FString Reason;
		TestFalse(TEXT("A custom key not describing the resource's identity is rejected"), Validation.IsValid(Custom, Reason));
	}

	// The custom resource is untracked: its own key is built directly.
	auto BuildCustomId = [&Custom]()
	{
		FMaterialShaderMapId Id;
		Custom.BuildShaderMapId(Id, nullptr);
		return Id;
	};
	const FGuid StateId = Material.StateId;
	TestGuardDetectsRawChange(*this, TEXT("custom key, base state id"), Custom, TEXT("base material"), EKeyChange::Unchanged,
		[&Material]() { Material.StateId = FGuid::NewGuid(); },
		[&Material, StateId]() { Material.StateId = StateId; },
		[]() {}, BuildCustomId);
	TestGuardDetectsRawChange(*this, TEXT("custom key, collection reference"), Custom, TEXT("collection"), EKeyChange::Unchanged,
		[&Fixture]() { Fixture.Parameter->Collection = Fixture.OtherDerived.Get(); },
		[&Fixture]() { Fixture.Parameter->Collection = Fixture.Derived.Get(); },
		[]() {}, BuildCustomId);
	const FGuid CustomMaterialId = Custom.MaterialId;
	TestGuardDetectsRawChange(*this, TEXT("custom key, resource identity"), Custom, TEXT("key identity"), EKeyChange::Changes,
		[&Custom]() { Custom.MaterialId = FGuid::NewGuid(); },
		[&Custom, CustomMaterialId]() { Custom.MaterialId = CustomMaterialId; },
		[]() {}, BuildCustomId);
	return true;
}

namespace MaterialAsyncCacheRecoveryTests
{
	/** A raw change that bypasses every cancellation hook while a cache is pending, so only the production guard can reject the attempt. */
	enum class ERawChange : uint8
	{
		/** SetPermutationParameters of the parent, flipping the static switch the pending child inherits. */
		ParentStaticParameters,
		/** The pending child's Parent assigned to a parent resolving the inherited switch the other way. */
		Reparent,
		/** The derived collection's state id renewed and the material's cached data rebuilt, without Modify or PreEditChange on either. */
		DerivedCollection,
	};

	static const TCHAR* LexToString(ERawChange Change)
	{
		switch (Change)
		{
		case ERawChange::ParentStaticParameters:
			return TEXT("StaticParams");
		case ERawChange::Reparent:
			return TEXT("Reparent");
		default:
			return TEXT("Collection");
		}
	}

	/**
	 * The fixture of a raw change while a cache is pending: Child (overriding ChildOwnSwitch) under Parent (InheritedSwitch false), with
	 * NewParent (InheritedSwitch true) on the same base, or the collection fixture for DerivedCollection. Owner is the pending interface.
	 */
	struct FRawChangeFixture
	{
		ERawChange Change = ERawChange::ParentStaticParameters;
		FInheritedSwitchFixture Base;
		TStrongObjectPtr<UMaterialInstanceConstant> Parent;
		TStrongObjectPtr<UMaterialInstanceConstant> NewParent;
		TStrongObjectPtr<UMaterialInstanceConstant> Child;
		FCollectionFixture Collection;
		UMaterialInterface* Owner = nullptr;

		TArray<UMaterialInterface*> GetInterfaces() const
		{
			TArray<UMaterialInterface*> Interfaces;
			for (UMaterialInterface* Interface : { (UMaterialInterface*)Child.Get(), (UMaterialInterface*)Parent.Get(), (UMaterialInterface*)NewParent.Get(),
				(UMaterialInterface*)Base.Material.Get(), (UMaterialInterface*)Collection.Material.Get() })
			{
				if (Interface)
				{
					Interfaces.Add(Interface);
				}
			}
			return Interfaces;
		}

		void CleanUp()
		{
			for (TStrongObjectPtr<UMaterialInstanceConstant>* Instance : { &Child, &NewParent, &Parent })
			{
				if (*Instance)
				{
					CleanUpTrackedInstance(**Instance);
					Instance->Reset();
				}
			}
			if (Base.Material)
			{
				CleanUpTrackedMaterial(*Base.Material);
				Base.Material.Reset();
			}
			Collection.CleanUp();
		}
	};

	/** Creates the fixture of Change without caching anything pending yet. Completed parents are cached here. */
	static bool CreateRawChangeFixture(FAutomationTestBase& Test, ERawChange Change, FRawChangeFixture& Fixture)
	{
		Fixture.Change = Change;
		if (Change == ERawChange::DerivedCollection)
		{
			if (!CreateCollectionFixture(Test, Fixture.Collection))
			{
				return false;
			}
			Fixture.Owner = Fixture.Collection.Material.Get();
			return true;
		}

		Fixture.Base = CreateInheritedSwitchFixture();
		Fixture.Parent.Reset(NewObject<UMaterialInstanceConstant>(GetTransientPackage(), NAME_None, RF_Transient));
		Fixture.NewParent.Reset(NewObject<UMaterialInstanceConstant>(GetTransientPackage(), NAME_None, RF_Transient));
		Fixture.Child.Reset(NewObject<UMaterialInstanceConstant>(GetTransientPackage(), NAME_None, RF_Transient));
		SetUpInheritingChain(*Fixture.Base.Material, *Fixture.Parent, *Fixture.Child);
		Fixture.NewParent->GetPartial<FMaterialInstanceConstantBuildData>().SetParentEditorOnly(Fixture.Base.Material.Get(), false);
		Fixture.NewParent->GetPartial<FMaterialInstanceBuildData>().SetStaticSwitchParameterValueEditorOnly(FMaterialParameterInfo(InheritedSwitchName), true);
		Fixture.Parent->InitStaticPermutation(EMaterialShaderPrecompileMode::None);
		Fixture.NewParent->InitStaticPermutation(EMaterialShaderPrecompileMode::None);
		// Match InitStaticPermutation's inherited base properties before any key is predicted.
		Fixture.Child->UpdateOverridableBaseProperties();
		Fixture.Owner = Fixture.Child.Get();
		return true;
	}

	/** Leaves the cache of the fixture's owner pending on its translation lookup, as its PostLoad does. */
	static void BeginRawChangeFixturePending(FRawChangeFixture& Fixture)
	{
		if (Fixture.Change == ERawChange::DerivedCollection)
		{
			BeginPendingCache(*Fixture.Collection.Material);
		}
		else
		{
			FMaterialAsyncCacheTracker::FAllowPendingScope AllowPending;
			Fixture.Child->InitStaticPermutation(EMaterialShaderPrecompileMode::None);
		}
	}

	/** Makes the raw change of the fixture: no Modify, PreEditChange, cancellation hook or recache. */
	static bool ApplyRawChange(FAutomationTestBase& Test, FRawChangeFixture& Fixture)
	{
		switch (Fixture.Change)
		{
		case ERawChange::ParentStaticParameters:
		{
			FStaticParameterSet Changed = Fixture.Parent->GetStaticParameters();
			if (!FlipStaticSwitch(Changed, InheritedSwitchName))
			{
				Test.AddError(TEXT("The parent does not override the inherited switch."));
				return false;
			}
			SetPermutationParametersRaw(*Fixture.Parent, Changed);
			return true;
		}
		case ERawChange::Reparent:
			Fixture.Child->Parent = Fixture.NewParent.Get();
			return true;
		default:
			// As the derived collection's UpdateOverrides and the material's rebuilt cached data after an ancestor layout change, with the
			// material's PreEditChange (the hook) skipped: the recovered attempt can then be keyed on the derived collection's new id.
			Fixture.Collection.Derived->StateId = FGuid::NewGuid();
			Fixture.Collection.Material->UpdateCachedExpressionData();
			return true;
		}
	}

	/** The same inheriting chain on another base (another state id, so another shader map id and key), seeding an old key. */
	struct FChainSeedFixture
	{
		FInheritedSwitchFixture Base;
		TStrongObjectPtr<UMaterialInstanceConstant> Parent;
		TStrongObjectPtr<UMaterialInstanceConstant> Child;

		void CleanUp()
		{
			for (TStrongObjectPtr<UMaterialInstanceConstant>* Instance : { &Child, &Parent })
			{
				if (*Instance)
				{
					CleanUpTrackedInstance(**Instance);
					Instance->Reset();
				}
			}
			if (Base.Material)
			{
				CleanUpTrackedMaterial(*Base.Material);
				Base.Material.Reset();
			}
		}
	};

	/**
	 * Translates the old permutation of an inheriting chain (parent InheritedSwitch false, child overriding ChildOwnSwitch) on another base,
	 * and copies it under OldKey, the tested child's predicted key, through ScratchResource. A shader map of the seed chain cannot serve the
	 * tested child from memory: their shader map ids differ.
	 */
	static bool SeedOldKeyFromEquivalentChain(FAutomationTestBase& Test, FChainSeedFixture& Seed, EShaderPlatform Platform, const FIoHash& OldKey,
		const FMaterialShaderMapId& OldShaderMapId, const FMaterialResource& ScratchResource, FStoredTranslation& OutSeeded)
	{
		Seed.Base = CreateInheritedSwitchFixture();
		Seed.Parent.Reset(NewObject<UMaterialInstanceConstant>(GetTransientPackage(), NAME_None, RF_Transient));
		Seed.Child.Reset(NewObject<UMaterialInstanceConstant>(GetTransientPackage(), NAME_None, RF_Transient));
		SetUpInheritingChain(*Seed.Base.Material, *Seed.Parent, *Seed.Child);
		Seed.Parent->InitStaticPermutation(EMaterialShaderPrecompileMode::None);
		Seed.Child->InitStaticPermutation(EMaterialShaderPrecompileMode::None);

		FMaterialResource* SeedResource = Seed.Child->GetMaterialResource(Platform);
		if (!SeedResource || FMaterialAsyncCacheTracker::Get().IsPending(*SeedResource) || !FinishShaderMap(*SeedResource))
		{
			Test.AddError(TEXT("The seed child has no completed resource and shader map."));
			return false;
		}
		FIoHash SeedKey;
		const FMaterialShaderMapId SeedShaderMapId = BuildCurrentShaderMapId(*SeedResource, &SeedKey);
		if (SeedShaderMapId == OldShaderMapId || SeedKey == OldKey)
		{
			Test.AddError(TEXT("The seed child has the tested child's shader map id or key."));
			return false;
		}
		FStoredTranslation SeedTranslation;
		if (!WaitForTranslationInDDC(SeedKey, *SeedResource, SeedTranslation))
		{
			Test.AddError(TEXT("The seed translation of the old permutation did not reach the DDC."));
			return false;
		}
		MaterialTranslation::PutMIRTranslationToDDC(OldKey, ScratchResource, SeedTranslation.CompilationOutput, SeedTranslation.ShaderStringParameters, SeedTranslation.Environment);
		if (!WaitForTranslationInDDC(OldKey, ScratchResource, OutSeeded))
		{
			Test.AddError(TEXT("The seeded translation is not readable under the tested child's old key."));
			return false;
		}
		return true;
	}

	/** Reacquires the resource after every tick: rejection recovery can replace the old resource. */
	static bool TickUntilNotPending(const UMaterialInterface& Owner, EShaderPlatform Platform, double TimeoutSeconds = 30.0)
	{
		FMaterialAsyncCacheTracker& Tracker = FMaterialAsyncCacheTracker::Get();
		const double EndTime = FPlatformTime::Seconds() + TimeoutSeconds;
		while (const FMaterialResource* Resource = Owner.GetMaterialResource(Platform))
		{
			if (!Tracker.IsPending(*Resource))
			{
				return true;
			}
			Tracker.ProcessReady();
			if (FPlatformTime::Seconds() > EndTime)
			{
				return false;
			}
			FPlatformProcess::Sleep(0.01f);
		}
		return false;
	}

	/** The material the reference translations of Owner use: its base. Instances translate with their static parameters. */
	static bool TranslateOwnerReference(FAutomationTestBase& Test, UMaterialInterface& Owner, EShaderPlatform Platform, EMaterialQualityLevel::Type QualityLevel,
		const FMaterialShaderMapId& ShaderMapId, FMaterialCompilationOutput& OutOutput, TRefCountPtr<FSharedShaderCompilerEnvironment>* OutEnvironment = nullptr)
	{
		UMaterial* Base = Owner.GetMaterial();
		if (!Base)
		{
			Test.AddError(TEXT("The owner has no base material."));
			return false;
		}
		return TranslateReference(Test, *Base, Cast<UMaterialInstance>(&Owner), Platform, QualityLevel, ShaderMapId, OutOutput, OutEnvironment);
	}
}

// A cache pending after load whose inputs then change through a raw API that bypasses every cancellation hook (a parent's
// SetPermutationParameters, a raw Parent assignment, or a derived collection renewal with the material's cached data rebuilt) must be
// rejected by the production guard when it finishes, whichever route finishes it (a getter, or the tracker on tick), and recovered under
// the current inputs. The production rejection logs a warning, captured here: exactly one rejection per variant, the recovered shader map
// is keyed and filled from the current inputs (uniform expressions, generated code and environment of the stored translation), nothing is
// stored under the rejected key when it missed, and a translation already there (seeded from an equivalent chain) is neither consumed nor
// overwritten. Writes to the translation DDC: only run with an isolated DDC.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialCacheAttemptRejectionRecoveryTest,
	"System.Engine.Materials.AsyncCacheRecovery.AttemptValidation.RawChangeIsRejectedAtFinishAndRecovered",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialCacheAttemptRejectionRecoveryTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAsyncCacheRecoveryTests;
	// The tracked paths only run with the feature on: keep it on whatever the configured value.
	const TGuardConsoleVariable<bool> AsyncTranslationOnLoad(TEXT("r.Material.AsyncTranslationOnLoad"), true);
	// Only a validated attempt can be rejected.
	const TGuardConsoleVariable<bool> AsyncCacheValidation(TEXT("r.Material.AsyncCacheValidation"), true);

	// Only the hierarchy backend counts detached modern Put requests in WaitForIdle.
	const IConsoleVariable* UseQueue = IConsoleManager::Get().FindConsoleVariable(TEXT("DDC.UseQueue"));
	if (UseQueue && UseQueue->GetBool())
	{
		AddInfo(TEXT("Skipped: the old-key absence check requires DDC.UseQueue=0 to drain detached writes."));
		return true;
	}

	FMaterialAsyncCacheTracker& Tracker = FMaterialAsyncCacheTracker::Get();

	auto RunVariant = [this, &Tracker](ERawChange Change, bool bSeedOldKey, bool bTickRecovery) -> bool
	{
		const FString VariantName = FString::Printf(TEXT("%s, old key %s, %s recovery"), LexToString(Change), bSeedOldKey ? TEXT("hit") : TEXT("miss"),
			bTickRecovery ? TEXT("tick") : TEXT("getter-time"));
		AddInfo(FString::Printf(TEXT("Variant: %s."), *VariantName));

		FRawChangeFixture Fixture;
		FChainSeedFixture Seed;
		ON_SCOPE_EXIT
		{
			Seed.CleanUp();
			Fixture.CleanUp();
		};
		if (!CreateRawChangeFixture(*this, Change, Fixture))
		{
			return false;
		}
		UMaterialInterface& Owner = *Fixture.Owner;
		FString SkipReason;
		if (!CanLeaveCachePending(*Owner.GetMaterial(), SkipReason))
		{
			AddInfo(FString::Printf(TEXT("Skipped (%s): %s."), *VariantName, *SkipReason));
			return true;
		}
		// The production guard rejects the stale attempt exactly once, and not its recovery. Checked when the test ends.
		AddExpectedMessagePlain(FString::Printf(TEXT("%s %s ("), StaleAttemptRejectionPrefix, *Owner.GetPathName()), ELogVerbosity::Warning,
			EAutomationExpectedMessageFlags::Contains, 1);

		const EShaderPlatform ShaderPlatform = GetCachedShaderPlatform();

		// An untracked resource for the owner, to predict, seed and read its keys without finishing its pending cache.
		FMaterialResource ScratchResource;
		FIoHash ExpectedOldKey;
		FStoredTranslation SeededTranslation;
		if (bSeedOldKey)
		{
			// The key the pending cache will look up, seeded before the cache begins. The completed parent has the child's quality level.
			UTEST_TRUE(TEXT("Only the instance changes are seeded from an equivalent chain"), Change != ERawChange::DerivedCollection);
			FMaterialResource* ParentResource = Fixture.Parent->GetMaterialResource(ShaderPlatform);
			UTEST_NOT_NULL(TEXT("The parent has its own resource"), ParentResource);
			ScratchResource.SetMaterial(Owner.GetMaterial(), Cast<UMaterialInstance>(&Owner), ShaderPlatform, ParentResource->GetQualityLevel());
			const FMaterialShaderMapId ExpectedOldShaderMapId = BuildCurrentShaderMapId(ScratchResource, &ExpectedOldKey);
			if (!SeedOldKeyFromEquivalentChain(*this, Seed, ShaderPlatform, ExpectedOldKey, ExpectedOldShaderMapId, ScratchResource, SeededTranslation))
			{
				return false;
			}
		}

		BeginRawChangeFixturePending(Fixture);
		FMaterialResource* Resource = Owner.GetMaterialResource(ShaderPlatform);
		UTEST_NOT_NULL(TEXT("The owner has its own resource"), Resource);
		UTEST_TRUE(TEXT("The owner's resource is pending on its translation lookup"), Tracker.IsPending(*Resource));
		FIoHash OldKey;
		const FMaterialShaderMapId OldShaderMapId = BuildCurrentShaderMapId(*Resource, &OldKey);
		const EMaterialQualityLevel::Type QualityLevel = Resource->GetQualityLevel();
		if (bSeedOldKey)
		{
			UTEST_TRUE(TEXT("The pending lookup is for the seeded key"), OldKey == ExpectedOldKey);
		}
		else
		{
			// A read only: the pending lookup stores nothing before it finishes.
			ScratchResource.SetMaterial(Owner.GetMaterial(), Cast<UMaterialInstance>(&Owner), ShaderPlatform, QualityLevel);
			FStoredTranslation Unexpected;
			UTEST_FALSE(TEXT("The old key is genuinely unseeded"), ReadTranslationFromDDC(OldKey, ScratchResource, Unexpected));
		}

		FMaterialCompilationOutput ReferenceOld;
		if (!TranslateOwnerReference(*this, Owner, ShaderPlatform, QualityLevel, OldShaderMapId, ReferenceOld))
		{
			return false;
		}
		if (bSeedOldKey)
		{
			UTEST_TRUE(TEXT("The seeded translation is the old inputs'"), HaveSameUniforms(SeededTranslation.CompilationOutput, ReferenceOld));
		}

		UTEST_TRUE(TEXT("Nothing finished the owner's cache before the raw change"), Tracker.IsPending(*Resource));
		if (!ApplyRawChange(*this, Fixture))
		{
			return false;
		}
		// The premise: if a hook handled the change, this test no longer exercises the guard and needs a new bypass.
		UTEST_TRUE(TEXT("The raw change bypassed every cancellation hook: only the guard can reject the attempt"), Tracker.IsPending(*Resource));
		const FMaterialShaderMapId ChangedShaderMapId = BuildCurrentShaderMapId(*Resource);
		UTEST_FALSE(TEXT("The raw change changes the owner's shader map id"), ChangedShaderMapId == OldShaderMapId);
		{
			const FMaterialCacheAttemptValidation Probe(*Resource, OldShaderMapId);
			FString Reason;
			UTEST_FALSE(TEXT("An attempt captured with the old id is invalid on the changed inputs"), Probe.IsValid(*Resource, Reason));
		}

		if (bTickRecovery)
		{
			TestTrue(TEXT("The tracker finished the owner's attempt on tick"), TickUntilNotPending(Owner, ShaderPlatform));
		}
		else
		{
			TArray<UTexture*> UsedTextures;
			Owner.GetUsedTextures(UsedTextures, TOptional<EMaterialQualityLevel::Type>(), TOptional<EShaderPlatform>());
		}

		TestTrue(TEXT("Recovery terminates: the fixture has no unfinished tracked state"), DrainTracker(Fixture.GetInterfaces()));

		FMaterialResource* RecoveredResource = Owner.GetMaterialResource(ShaderPlatform);
		UTEST_NOT_NULL(TEXT("The owner still has its own resource after recovery"), RecoveredResource);
		TestFalse(TEXT("Recovery left nothing pending for the owner"), Tracker.IsPending(*RecoveredResource));
		const FMaterialShaderMap* RecoveredShaderMap = FinishShaderMap(*RecoveredResource);
		UTEST_NOT_NULL(TEXT("The owner has a shader map after recovery"), RecoveredShaderMap);
		const FMaterialShaderMapId RecoveredShaderMapId = RecoveredShaderMap->GetShaderMapId();
		TestTrue(TEXT("The recovered shader map uses the owner's current shader map id"), RecoveredShaderMapId == BuildCurrentShaderMapId(*RecoveredResource));
		TestFalse(TEXT("The recovered shader map does not use the rejected shader map id"), RecoveredShaderMapId == OldShaderMapId);

		// Untracked: the owner is no longer pending.
		FMaterialCompilationOutput ReferenceNew;
		TRefCountPtr<FSharedShaderCompilerEnvironment> ReferenceNewEnvironment;
		if (!TranslateOwnerReference(*this, Owner, ShaderPlatform, QualityLevel, RecoveredShaderMapId, ReferenceNew, &ReferenceNewEnvironment))
		{
			return false;
		}
		TestTrue(TEXT("The recovered shader map holds the current inputs' uniform expressions"),
			HaveSameUniforms(RecoveredShaderMap->GetCompilationOutput(), ReferenceNew));
		if (Change != ERawChange::DerivedCollection)
		{
			UTEST_FALSE(TEXT("The instance change translates to different uniform expressions"), HaveSameUniforms(ReferenceOld, ReferenceNew));
			TestFalse(TEXT("The recovered shader map does not hold the old inputs' uniform expressions"),
				HaveSameUniforms(RecoveredShaderMap->GetCompilationOutput(), ReferenceOld));
		}

		// Drain all writes before checking the old key: observing the new key alone does not rule out a delayed old-key Put.
		UE::DerivedData::GetCache().WaitForIdle();
		FStoredTranslation OldTranslation;
		const bool bOldKeyHit = ReadTranslationFromDDC(OldKey, ScratchResource, OldTranslation);
		if (bSeedOldKey)
		{
			TestTrue(TEXT("The seeded translation is still under the rejected key"), bOldKeyHit);
			TestTrue(TEXT("The rejected key still holds the old inputs' translation"),
				bOldKeyHit && HaveSameUniforms(OldTranslation.CompilationOutput, ReferenceOld));
		}
		else
		{
			TestFalse(TEXT("Nothing was stored under the rejected key"), bOldKeyHit);
		}

		const FIoHash RecoveredKey = MaterialTranslation::FindOrComputeMIRTranslationDDCKeyHash(*RecoveredResource, RecoveredShaderMapId);
		TestTrue(TEXT("The recovered key differs from the rejected one"), RecoveredKey != OldKey);
		FStoredTranslation RecoveredTranslation;
		const bool bRecoveredKeyHit = WaitForTranslationInDDC(RecoveredKey, *RecoveredResource, RecoveredTranslation);
		TestTrue(TEXT("Recovery stored its translation under the recovered key"), bRecoveredKeyHit);
		if (bRecoveredKeyHit)
		{
			TestStoredTranslationMatches(*this, TEXT("The recovered key's translation is the current inputs'"), RecoveredTranslation, ShaderPlatform,
				ReferenceNew, *ReferenceNewEnvironment);
		}
		return true;
	};

	// The return values only report fatal fixture failures; non-fatal checks are recorded on the test.
	bool bAllRan = true;
	for (const ERawChange Change : { ERawChange::ParentStaticParameters, ERawChange::Reparent })
	{
		bAllRan &= RunVariant(Change, false, false);
		bAllRan &= RunVariant(Change, true, true);
	}
	bAllRan &= RunVariant(ERawChange::DerivedCollection, false, false);
	bAllRan &= RunVariant(ERawChange::DerivedCollection, false, true);
	return bAllRan;
}

namespace MaterialAsyncCacheRecoveryTests
{
	/** A change of a material that runs no Modify and no PreEditChange. */
	enum class EUnnotifiedEdit : uint8
	{
		/** The first use of the base material with a new mesh type. */
		UsageOfBase,
		/** The first use of the child instance with a new mesh type. */
		UsageOfChild,
		/** The recache of the base material after an edit of a texture it reads. */
		TextureRecache,
		/** The parent instance is recompiled. */
		ParentRecompile,
		/** The parent instance's static permutation is initialized again. */
		ParentStaticPermutation,
		/** A swap of two layers is run on the parent instance, which has none. */
		ParentLayerSwap,
		/** The removal of a layer is run on the parent instance, which has none. */
		ParentLayerRemove,
		/** The parent instance's parameter names are brought up to date with its base material. */
		ParentParameterNames,
	};

	static const TCHAR* LexToString(EUnnotifiedEdit Edit)
	{
		switch (Edit)
		{
		case EUnnotifiedEdit::UsageOfBase: return TEXT("asked of the base");
		case EUnnotifiedEdit::UsageOfChild: return TEXT("asked of the child");
		case EUnnotifiedEdit::TextureRecache: return TEXT("texture recache");
		case EUnnotifiedEdit::ParentRecompile: return TEXT("parent recompile");
		case EUnnotifiedEdit::ParentStaticPermutation: return TEXT("parent static permutation");
		case EUnnotifiedEdit::ParentLayerSwap: return TEXT("parent layer swap");
		case EUnnotifiedEdit::ParentLayerRemove: return TEXT("parent layer remove");
		case EUnnotifiedEdit::ParentParameterNames: return TEXT("parent parameter names");
		}
		return TEXT("unknown");
	}
}

// The first use of a material with a new mesh type sets the usage flag on the base material and renews its state id, with no Modify and
// no PreEditChange, whether it is asked of the base or of an instance. The recache after an edit of a texture the material reads renews
// the state id the same way. A child instance with its own static permutation whose cache is pending after load was begun under the
// base's old state id, so the tracker must be told of the change and the child must not be finished as that attempt: no stale attempt
// is rejected, and the child ends with a shader map. The writes on the parent instance (a recompile, its static permutation, its layer
// indices, its parameter names) notify nothing either, and the child reads what they write: each ends the child's pending cache.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAsyncCacheUnnotifiedEditTest,
	"System.Engine.Materials.AsyncCacheRecovery.UnnotifiedEditWhilePending",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAsyncCacheUnnotifiedEditTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAsyncCacheRecoveryTests;
	// The tracked paths only run with the feature on: keep it on whatever the configured value.
	const TGuardConsoleVariable<bool> AsyncTranslationOnLoad(TEXT("r.Material.AsyncTranslationOnLoad"), true);
	// Only a validated attempt can be rejected.
	const TGuardConsoleVariable<bool> AsyncCacheValidation(TEXT("r.Material.AsyncCacheValidation"), true);

	FMaterialAsyncCacheTracker& Tracker = FMaterialAsyncCacheTracker::Get();

	auto RunVariant = [this, &Tracker](EUnnotifiedEdit Edit) -> bool
	{
		const TCHAR* VariantName = LexToString(Edit);

		const int32 RejectionsBefore = CountStaleAttemptRejections(ExecutionInfo);

		FInheritedSwitchFixture Base = CreateInheritedSwitchFixture();
		TStrongObjectPtr<UMaterialInstanceConstant> Parent(NewObject<UMaterialInstanceConstant>(GetTransientPackage(), NAME_None, RF_Transient));
		TStrongObjectPtr<UMaterialInstanceConstant> Child(NewObject<UMaterialInstanceConstant>(GetTransientPackage(), NAME_None, RF_Transient));
		ON_SCOPE_EXIT
		{
			CleanUpTrackedInstance(*Child);
			CleanUpTrackedInstance(*Parent);
			CleanUpTrackedMaterial(*Base.Material);
		};

		// Usage flags only exist for materials applied to meshes.
		Base.Material->MaterialDomain = MD_Surface;
		Base.Material->PostEditChange();

		FString SkipReason;
		if (!CanLeaveCachePending(*Base.Material, SkipReason))
		{
			AddInfo(FString::Printf(TEXT("Skipped (%s): %s."), VariantName, *SkipReason));
			return true;
		}

		SetUpInheritingChain(*Base.Material, *Parent, *Child);
		Parent->InitStaticPermutation(EMaterialShaderPrecompileMode::None);
		Child->UpdateOverridableBaseProperties();
		{
			FMaterialAsyncCacheTracker::FAllowPendingScope AllowPending;
			Child->InitStaticPermutation(EMaterialShaderPrecompileMode::None);
		}

		const EShaderPlatform ShaderPlatform = GetCachedShaderPlatform();
		FMaterialResource* Resource = Child->GetMaterialResource(ShaderPlatform);
		UTEST_NOT_NULL(TEXT("The child has its own resource"), Resource);
		UTEST_TRUE(TEXT("The child's resource is pending on its translation lookup"), Tracker.IsPending(*Resource));
		UTEST_FALSE(TEXT("The usage flag starts unset"), Base.Material->GetUsageByFlag(MATUSAGE_SkeletalMesh));
		const FGuid OldBaseStateId = Base.Material->StateId;
		const uint64 OldEditGeneration = Tracker.GetEditGeneration();

		switch (Edit)
		{
		case EUnnotifiedEdit::UsageOfBase:
		case EUnnotifiedEdit::UsageOfChild:
		{
			UMaterialInterface& Asked = Edit == EUnnotifiedEdit::UsageOfChild ? static_cast<UMaterialInterface&>(*Child) : static_cast<UMaterialInterface&>(*Base.Material);
			const bool bUsable = Asked.CheckMaterialUsage(MATUSAGE_SkeletalMesh);
			TestTrue(FString::Printf(TEXT("%s: the material can be used with the mesh type"), VariantName), bUsable);
			break;
		}
		case EUnnotifiedEdit::TextureRecache:
			Base.Material->GetPartial<FMaterialBuildData>().UpdateMaterialShaderCacheAndTextureReferences();
			TestTrue(FString::Printf(TEXT("%s: the base's state id is renewed"), VariantName), Base.Material->StateId != OldBaseStateId);
			break;
		case EUnnotifiedEdit::ParentRecompile:
			Parent->ForceRecompileForRendering(EMaterialShaderPrecompileMode::None);
			break;
		case EUnnotifiedEdit::ParentStaticPermutation:
			Parent->InitStaticPermutation(EMaterialShaderPrecompileMode::None);
			break;
		case EUnnotifiedEdit::ParentLayerSwap:
			Parent->SwapLayerParameterIndices(1, 2);
			break;
		case EUnnotifiedEdit::ParentLayerRemove:
			Parent->RemoveLayerParameterIndex(0);
			break;
		case EUnnotifiedEdit::ParentParameterNames:
			Parent->GetPartial<FMaterialInstanceBuildData>().UpdateParameterNames();
			break;
		}

		TestTrue(FString::Printf(TEXT("%s: the tracker is told of the change"), VariantName), Tracker.GetEditGeneration() != OldEditGeneration);

		if (Edit == EUnnotifiedEdit::UsageOfChild)
		{
			// An instance with its own static permutation keeps its own usage flags.
			AddInfo(FString::Printf(TEXT("%s: the base %s the usage flag and its state id is %s."), VariantName,
				Base.Material->GetUsageByFlag(MATUSAGE_SkeletalMesh) ? TEXT("has") : TEXT("does not have"),
				Base.Material->StateId != OldBaseStateId ? TEXT("renewed") : TEXT("unchanged")));
		}
		else if (Edit == EUnnotifiedEdit::UsageOfBase)
		{
			TestTrue(FString::Printf(TEXT("%s: the base has the usage flag"), VariantName), Base.Material->GetUsageByFlag(MATUSAGE_SkeletalMesh));
			TestTrue(FString::Printf(TEXT("%s: the base's state id is renewed"), VariantName), Base.Material->StateId != OldBaseStateId);
		}

		FMaterialResource* ResourceAfter = Child->GetMaterialResource(ShaderPlatform);
		TestFalse(FString::Printf(TEXT("%s: the change ends the child's pending cache"), VariantName), ResourceAfter && Tracker.IsPending(*ResourceAfter));

		if (Edit != EUnnotifiedEdit::UsageOfBase && Edit != EUnnotifiedEdit::UsageOfChild)
		{
			// Only the usage flag caches the child again itself. The others leave it to their caller's update scope or to the
			// tracker; a getter that needs the child before then finishes it.
			Tracker.FinishPendingFor(*Child);
		}

		TestTrue(FString::Printf(TEXT("%s: the child's cache finishes"), VariantName), TickUntilNotPending(*Child, ShaderPlatform));
		TestEqual(FString::Printf(TEXT("%s: stale attempts rejected"), VariantName), CountStaleAttemptRejections(ExecutionInfo) - RejectionsBefore, 0);

		ResourceAfter = Child->GetMaterialResource(ShaderPlatform);
		UTEST_NOT_NULL(TEXT("The child still has its own resource"), ResourceAfter);
		TestNotNull(FString::Printf(TEXT("%s: the child has a shader map"), VariantName), FinishShaderMap(*ResourceAfter));
		return true;
	};

	// The return values only report fatal fixture failures; non-fatal checks are recorded on the test.
	bool bAllRan = true;
	for (const EUnnotifiedEdit Edit : { EUnnotifiedEdit::UsageOfBase, EUnnotifiedEdit::UsageOfChild, EUnnotifiedEdit::TextureRecache,
		EUnnotifiedEdit::ParentRecompile, EUnnotifiedEdit::ParentStaticPermutation, EUnnotifiedEdit::ParentLayerSwap,
		EUnnotifiedEdit::ParentLayerRemove, EUnnotifiedEdit::ParentParameterNames })
	{
		bAllRan &= RunVariant(Edit);
	}
	return bAllRan;
}

namespace MaterialAsyncCacheRecoveryTests
{
	template<typename ExpressionType>
	static ExpressionType* AddFunctionExpression(UMaterialFunction& Function)
	{
		ExpressionType* Expression = NewObject<ExpressionType>(&Function);
		Function.GetPartial<FMaterialFunctionBuildData>().GetExpressionCollection().AddExpression(Expression);
		Expression->Function = &Function;
		return Expression;
	}

	static const FName AppliedFunctionParameterName(TEXT("MaterialAsyncCacheAppliedFunctionParameter"));

	/** A material function whose single output is a scalar parameter. */
	static UMaterialFunction* CreateParameterFunction(float DefaultValue)
	{
		UMaterialFunction* Function = NewObject<UMaterialFunction>(GetTransientPackage(), NAME_None, RF_Transient);
		UMaterialExpressionScalarParameter* Parameter = AddFunctionExpression<UMaterialExpressionScalarParameter>(*Function);
		Parameter->ParameterName = AppliedFunctionParameterName;
		Parameter->DefaultValue = DefaultValue;
		Parameter->UpdateParameterGuid(true, false);
		UMaterialExpressionFunctionOutput* Output = AddFunctionExpression<UMaterialExpressionFunctionOutput>(*Function);
		Output->OutputName = TEXT("Result");
		Output->A.Connect(0, Parameter);
		Output->ConditionallyGenerateId(true);
		return Function;
	}

	/** A MIR material whose emissive color is a call of the function. Not compiled: a shader map in memory would keep its cache from being left pending. */
	static UMaterial* CreateFunctionUser(UMaterialFunctionInterface& Function)
	{
		UMaterial* Material = CreateMirMaterial();
		UMaterialExpressionMaterialFunctionCall* Call = AddExpression<UMaterialExpressionMaterialFunctionCall>(*Material);
		Call->SetMaterialFunction(&Function);
		Material->GetEditorOnlyData()->EmissiveColor.Connect(0, Call);
		Material->UpdateCachedExpressionData();
		return Material;
	}
}

namespace MaterialAsyncCacheRecoveryTests
{
	/** What a function editor writes while a material that reads it has a pending cache. */
	enum class EFunctionEdit : uint8
	{
		/** The function editor overwrites the function the material uses. */
		Overwrite,
		/** The function editor sets a parameter default on a function that calls the function the material uses. */
		ParameterDefault,
		/** The function instance editor writes the instance that the instance the material uses is derived from. */
		InstanceFinal,
		/** The function is about to change a second time in one frame, as on an undo that follows an edit. */
		FunctionPreEditTwice,
		/** An expression of the function is about to change a second time in one frame. */
		ExpressionPreEditTwice,
	};

	static const TCHAR* LexToString(EFunctionEdit Edit)
	{
		switch (Edit)
		{
		case EFunctionEdit::Overwrite: return TEXT("overwrite");
		case EFunctionEdit::ParameterDefault: return TEXT("parameter default");
		case EFunctionEdit::InstanceFinal: return TEXT("instance final");
		case EFunctionEdit::FunctionPreEditTwice: return TEXT("function pre-edit twice");
		case EFunctionEdit::ExpressionPreEditTwice: return TEXT("expression pre-edit twice");
		}
		return TEXT("unknown");
	}
}

// Apply in the function editors writes an asset that a material whose cache is pending after load reads. Each cancels before it writes:
// - The material function editor overwrites the original function in place by duplicating the edited copy over it, which gives it a new
//   state id. It cancels by the function's state id before the overwrite; the cancellation in the update that follows looks up the new id.
// - Setting a parameter default writes the parameter expressions of the function and of every function it calls. Each function is
//   cancelled before its expressions are written, which reaches a material that only uses a called function.
// - The function instance editor writes the original instance and enforces the final rule on the instances derived from it. One
//   cancellation on the edited instance reaches a material that uses a derived instance: the caches of a material list the whole parent
//   chain of a function instance it calls.
// - A function or one of its expressions that is about to change, on an undo for one, cancels on every such notification: the
//   notification of a modified object is only sent once per object per frame, and an earlier one in the frame used it up.
// In each case the material's cache is no longer pending when the asset is written or once it is notified, no stale attempt is rejected,
// and the material ends with a shader map. The steps of the first three cases are those of FMaterialEditor::UpdateOriginalMaterial,
// UMaterialEditorPreviewParameters::ApplySourceFunctionChanges, UMaterialEditorInstanceConstant::ApplySourceFunctionChanges and
// UMaterialEditingLibrary::UpdateMaterialFunction, without the editor.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAsyncCacheFunctionApplyTest,
	"System.Engine.Materials.AsyncCacheRecovery.FunctionApplyWhilePending",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAsyncCacheFunctionApplyTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAsyncCacheRecoveryTests;
	// The tracked paths only run with the feature on: keep it on whatever the configured value.
	const TGuardConsoleVariable<bool> AsyncTranslationOnLoad(TEXT("r.Material.AsyncTranslationOnLoad"), true);
	// Only a validated attempt can be rejected.
	const TGuardConsoleVariable<bool> AsyncCacheValidation(TEXT("r.Material.AsyncCacheValidation"), true);

	FMaterialAsyncCacheTracker& Tracker = FMaterialAsyncCacheTracker::Get();

	auto RunVariant = [this, &Tracker](EFunctionEdit Edit) -> bool
	{
		const TCHAR* VariantName = LexToString(Edit);
		const int32 RejectionsBefore = CountStaleAttemptRejections(ExecutionInfo);

		// The function that holds the parameter, and what the material uses: the function itself, or an instance derived from an
		// instance of it.
		TStrongObjectPtr<UMaterialFunction> Function(CreateParameterFunction(0.25f));
		TStrongObjectPtr<UMaterialFunction> Caller;
		TStrongObjectPtr<UMaterialFunctionInstance> Instance;
		TStrongObjectPtr<UMaterialFunctionInstance> Derived;
		UMaterialFunctionInterface* Used = Function.Get();
		if (Edit == EFunctionEdit::ParameterDefault)
		{
			Caller.Reset(NewObject<UMaterialFunction>(GetTransientPackage(), NAME_None, RF_Transient));
			UMaterialExpressionMaterialFunctionCall* Call = AddFunctionExpression<UMaterialExpressionMaterialFunctionCall>(*Caller);
			Call->SetMaterialFunction(Function.Get());
			UMaterialExpressionFunctionOutput* Output = AddFunctionExpression<UMaterialExpressionFunctionOutput>(*Caller);
			Output->OutputName = TEXT("Result");
			Output->A.Connect(0, Call);
			Output->ConditionallyGenerateId(true);
			UTEST_TRUE(TEXT("The two functions have their own state ids"), Caller->StateId != Function->StateId);
		}
		else if (Edit == EFunctionEdit::InstanceFinal)
		{
			Instance.Reset(NewObject<UMaterialFunctionInstance>(GetTransientPackage(), NAME_None, RF_Transient));
			Instance->SetParent(Function.Get());
			Derived.Reset(NewObject<UMaterialFunctionInstance>(GetTransientPackage(), NAME_None, RF_Transient));
			Derived->SetParent(Instance.Get());
			UTEST_TRUE(TEXT("The two instances have their own state ids"), Instance->StateId != Derived->StateId);
			Used = Derived.Get();
		}

		TStrongObjectPtr<UMaterial> Material(CreateFunctionUser(*Used));
		ON_SCOPE_EXIT
		{
			CleanUpTrackedMaterial(*Material);
		};

		// The object the pre-edit cases notify: the function, or its parameter expression.
		UObject* PreEdited = nullptr;
		if (Edit == EFunctionEdit::FunctionPreEditTwice)
		{
			PreEdited = Function.Get();
		}
		else if (Edit == EFunctionEdit::ExpressionPreEditTwice)
		{
			for (UMaterialExpression* Expression : Function->GetExpressions())
			{
				if (Expression->IsA<UMaterialExpressionScalarParameter>())
				{
					PreEdited = Expression;
				}
			}
			UTEST_NOT_NULL(TEXT("The function has its parameter expression"), PreEdited);
		}
		if (PreEdited)
		{
			// The first notification of the frame, before anything is pending.
			PreEdited->PreEditChange(nullptr);
		}

		FString SkipReason;
		if (!CanLeaveCachePending(*Material, SkipReason))
		{
			AddInfo(FString::Printf(TEXT("Skipped (%s): %s."), VariantName, *SkipReason));
			return true;
		}

		const EShaderPlatform ShaderPlatform = GetCachedShaderPlatform();
		BeginPendingCache(*Material);
		FMaterialResource* Resource = Material->GetMaterialResource(ShaderPlatform);
		UTEST_NOT_NULL(TEXT("The material has a resource"), Resource);
		UTEST_TRUE(TEXT("The material's resource is pending on its translation lookup"), Tracker.IsPending(*Resource));

		// The asset the editor's update is given once it is written.
		UMaterialFunctionInterface* Updated = nullptr;
		switch (Edit)
		{
		case EFunctionEdit::Overwrite:
		{
			const FGuid OldFunctionStateId = Function->StateId;

			// The editor's working copy, with an edit.
			TStrongObjectPtr<UMaterialFunction> Edited(CastChecked<UMaterialFunction>(StaticDuplicateObject(Function.Get(), GetTransientPackage(), NAME_None, RF_Transient)));
			for (UMaterialExpression* Expression : Edited->GetExpressions())
			{
				if (UMaterialExpressionScalarParameter* Parameter = Cast<UMaterialExpressionScalarParameter>(Expression))
				{
					Parameter->DefaultValue = 0.75f;
				}
			}

			// Apply: the caches that use the function are cancelled while its state id is still the one they were begun under.
			CancelPendingMaterialCachesForEdit(*Function);
			TestFalse(FString::Printf(TEXT("%s: the cancellation before the write ends the material's pending cache"), VariantName), Tracker.IsPending(*Resource));

			// The original is overwritten in place. An object with a strong reference count cannot be constructed over, and nothing
			// collects garbage before the reference is taken again.
			UMaterialFunction* Original = Function.Get();
			Function.Reset();
			UMaterialFunction* Applied = CastChecked<UMaterialFunction>(StaticDuplicateObject(Edited.Get(), Original->GetOuter(), Original->GetFName(), RF_AllFlags, Original->GetClass()));
			Function.Reset(Applied);
			UTEST_TRUE(TEXT("The original function is overwritten in place"), Applied == Original);
			for (UMaterialExpression* Expression : Applied->GetExpressions())
			{
				Expression->Material = nullptr;
				Expression->Function = Applied;
			}
			TestTrue(TEXT("Overwriting the function renews its state id"), Applied->StateId != OldFunctionStateId);

			// The update that follows the overwrite cancels by the function's state id first.
			CancelPendingMaterialCachesForEdit(*Applied);
			Updated = Applied;
			break;
		}
		case EFunctionEdit::ParameterDefault:
		{
			FMaterialParameterMetadata NewDefault;
			NewDefault.Value = 0.75f;
			UTEST_TRUE(TEXT("The default is written"), Caller->GetPartial<FMaterialFunctionBuildData>().SetParameterValueEditorOnly(AppliedFunctionParameterName, NewDefault));
			TestFalse(FString::Printf(TEXT("%s: the write ends the material's pending cache"), VariantName), Tracker.IsPending(*Resource));
			Updated = Caller.Get();
			break;
		}
		case EFunctionEdit::InstanceFinal:
		{
			CancelPendingMaterialCachesForEdit(*Instance);
			TestFalse(FString::Printf(TEXT("%s: the cancellation before the write ends the material's pending cache"), VariantName), Tracker.IsPending(*Resource));
			Instance->bFinal = true;
			Instance->GetPartial<FMaterialFunctionInstanceBuildData>().EnforceFinal();
			Instance->GetPartial<FMaterialFunctionInstanceBuildData>().EnforceFinalOnDescendants();
			Updated = Instance.Get();
			break;
		}
		case EFunctionEdit::FunctionPreEditTwice:
		case EFunctionEdit::ExpressionPreEditTwice:
		{
			PreEdited->PreEditChange(nullptr);
			TestFalse(FString::Printf(TEXT("%s: the second notification ends the material's pending cache"), VariantName), Tracker.IsPending(*Resource));
			Updated = Function.Get();
			break;
		}
		}

		{
			FMaterialUpdateContext UpdateContext;
			Updated->ForceRecompileForRendering(UpdateContext, nullptr);
		}
		if (Edit != EFunctionEdit::Overwrite)
		{
			// The update recompiles the materials that use the asset it is given. A cancelled owner it does not reach caches again when
			// something needs it.
			Tracker.FinishPendingFor(*Material);
		}

		TestTrue(FString::Printf(TEXT("%s: the material's cache finishes"), VariantName), TickUntilNotPending(*Material, ShaderPlatform));
		TestEqual(FString::Printf(TEXT("%s: stale attempts rejected"), VariantName), CountStaleAttemptRejections(ExecutionInfo) - RejectionsBefore, 0);

		FMaterialResource* ResourceAfter = Material->GetMaterialResource(ShaderPlatform);
		UTEST_NOT_NULL(TEXT("The material still has a resource"), ResourceAfter);
		TestNotNull(FString::Printf(TEXT("%s: the material has a shader map"), VariantName), FinishShaderMap(*ResourceAfter));

		if (Edit == EFunctionEdit::Overwrite)
		{
			float DefaultValue = 0.0f;
			TestTrue(TEXT("The material reads the function's parameter"), Material->GetScalarParameterDefaultValue(FHashedMaterialParameterInfo(AppliedFunctionParameterName), DefaultValue));
			TestEqual(TEXT("The material reads the edited default"), DefaultValue, 0.75f);
		}
		return true;
	};

	// The return values only report fatal fixture failures; non-fatal checks are recorded on the test.
	bool bAllRan = RunVariant(EFunctionEdit::Overwrite);
	bAllRan &= RunVariant(EFunctionEdit::ParameterDefault);
	bAllRan &= RunVariant(EFunctionEdit::InstanceFinal);
	bAllRan &= RunVariant(EFunctionEdit::FunctionPreEditTwice);
	bAllRan &= RunVariant(EFunctionEdit::ExpressionPreEditTwice);
	return bAllRan;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
