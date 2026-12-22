// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Async/ParallelFor.h"
#include "Containers/Set.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "HAL/FileManager.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformTLS.h"
#include "Logging/LogVerbosity.h"
#include "MaterialExpressionIO.h"
#include "MaterialShared.h"
#include "Materials/Material.h"
#include "Materials/MaterialBuildData.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialExpressionComposite.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionConvert.h"
#include "Materials/MaterialExpressionDynamicParameter.h"
#include "Materials/MaterialExpressionFunctionInput.h"
#include "Materials/MaterialExpressionFunctionOutput.h"
#include "Materials/MaterialExpressionMaterialCache.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialExpressionPinBase.h"
#include "Materials/MaterialExpressionReroute.h"
#include "Materials/MaterialFunction.h"
#include "Materials/MaterialFunctionBuildData.h"
#include "Materials/MaterialInsights.h"
#include "Materials/MaterialSourceTemplate.h"
#include "Materials/StringTemplate.h"
#include "Materials/Translation/MaterialTranslator.h"
#include "MIR/MIRModule.h"
#include "Misc/Guid.h"
#include "Misc/OutputDevice.h"
#include "Misc/OutputDeviceRedirector.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Misc/ScopeRWLock.h"
#include "RHIGlobals.h"
#include "RHIShaderPlatform.h"
#include "RHIStrings.h"
#include "ShaderPlatformCachedIniValue.h"
#include "StaticParameterSet.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"

/**
 * Tests that code a material translation runs leaves alone the state that translations of other materials, or
 * the game thread, read at the same time.
 */
namespace UE::MaterialTranslationSharedStateTests
{
	template <typename ExpressionType>
	static ExpressionType* AddFunctionExpression(UMaterialFunction& InOutFunction)
	{
		ExpressionType* Expression = NewObject<ExpressionType>(&InOutFunction);
		InOutFunction.GetPartial<FMaterialFunctionBuildData>().GetExpressionCollection().AddExpression(Expression);
		Expression->Function = &InOutFunction;
		return Expression;
	}

	template <typename ExpressionType>
	static ExpressionType* AddMaterialExpression(UMaterial& InOutMaterial)
	{
		ExpressionType* Expression = NewObject<ExpressionType>(&InOutMaterial);
		InOutMaterial.GetPartial<FMaterialBuildData>().GetExpressionCollection().AddExpression(Expression);
		Expression->Material = &InOutMaterial;
		return Expression;
	}

	static UMaterialExpressionFunctionOutput* AddFunctionOutput(UMaterialFunction& InOutFunction, FName InName, UMaterialExpression* InSource)
	{
		UMaterialExpressionFunctionOutput* Output = AddFunctionExpression<UMaterialExpressionFunctionOutput>(InOutFunction);
		Output->OutputName = InName;
		Output->A.Connect(0, InSource);
		Output->ConditionallyGenerateId(true);
		return Output;
	}

	static bool AreSameOutputs(TConstArrayView<FExpressionOutput> A, TConstArrayView<FExpressionOutput> B)
	{
		if (A.Num() != B.Num())
		{
			return false;
		}
		for (int32 Index = 0; Index < A.Num(); ++Index)
		{
			if (!A[Index].OutputName.IsEqual(B[Index].OutputName, ENameCase::CaseSensitive)
				|| A[Index].Mask != B[Index].Mask
				|| A[Index].MaskR != B[Index].MaskR
				|| A[Index].MaskG != B[Index].MaskG
				|| A[Index].MaskB != B[Index].MaskB
				|| A[Index].MaskA != B[Index].MaskA)
			{
				return false;
			}
		}
		return true;
	}

	/** Whether Name is spelled exactly as Expected. FName equality ignores case, and the editor displays the spelling. */
	static bool IsSpelled(FName Name, const TCHAR* Expected)
	{
		return Name.ToString().Equals(Expected, ESearchCase::CaseSensitive);
	}

	/** Counts the log lines that contain a text, from construction to destruction. */
	class FLogLineCounter : public FOutputDevice
	{
	public:
		explicit FLogLineCounter(FString InText)
			: Text(MoveTemp(InText))
		{
			GLog->AddOutputDevice(this);
		}

		virtual ~FLogLineCounter() override
		{
			GLog->RemoveOutputDevice(this);
		}

		virtual void Serialize(const TCHAR* Message, ELogVerbosity::Type Verbosity, const FName& Category) override
		{
			if (FCString::Strstr(Message, *Text) != nullptr)
			{
				++NumLines;
			}
		}

		virtual bool CanBeUsedOnAnyThread() const override
		{
			return true;
		}

		virtual bool CanBeUsedOnMultipleThreads() const override
		{
			return true;
		}

		int32 GetNumLines() const
		{
			GLog->Flush();
			return NumLines.load();
		}

	private:
		const FString Text;
		std::atomic<int32> NumLines = 0;
	};

	/** Returns a shader platform whose console variable values come from another platform's configuration, or SP_NumPlatforms. */
	static EShaderPlatform FindOtherPlatformShaderPlatform()
	{
		for (int32 PlatformIndex = 0; PlatformIndex < SP_NumPlatforms; ++PlatformIndex)
		{
			const EShaderPlatform ShaderPlatform = EShaderPlatform(PlatformIndex);
			if (!FDataDrivenShaderPlatformInfo::IsValid(ShaderPlatform))
			{
				continue;
			}
			const EShaderPlatform EditorShaderPlatform = GetEditorShaderPlatform(ShaderPlatform);
			if (EditorShaderPlatform != GMaxRHIShaderPlatform
				&& ShaderPlatformToPlatformName(EditorShaderPlatform) != FName(FPlatformProperties::IniPlatformName()))
			{
				return ShaderPlatform;
			}
		}
		return SP_NumPlatforms;
	}

	/** Translates the material for the given target with the MIR translator, and returns the errors the translation reported. */
	static TArray<FString> TranslateForTarget(UMaterial& InMaterial, EShaderPlatform InShaderPlatform, EMaterialQualityLevel::Type InQualityLevel)
	{
		FMaterialResource Resource;
		Resource.SetMaterial(&InMaterial, nullptr, InShaderPlatform, InQualityLevel);
		FStaticParameterSet StaticParameters;
		Resource.GetStaticParameterSet(StaticParameters);

		// The textual dump of the module is made from the insights.
		FMaterialInsights Insights;
		TArray<FString> Errors;
		FTranslateMaterialParams Params;
		Params.Material = &Resource;
		Params.FeatureLevel = Resource.GetFeatureLevel();
		Params.QualityLevel = InQualityLevel;
		Params.StaticParameters = &StaticParameters;
		Params.TargetInsights = &Insights;
		Params.OutCompileErrors = &Errors;
		Params.bForceDisableTranslationDDC = true;

		MIR::FModule Module;
		FMaterialCompilationOutput CompilationOutput;
		MaterialTranslation::TranslateMaterialToMIR(Params, Module, CompilationOutput);
		return Errors;
	}

	/** Returns the files of a directory, none if it does not exist. */
	static TSet<FString> FindFilesInDirectory(const FString& InDirectory)
	{
		TSet<FString> Files;
		IFileManager::Get().IterateDirectory(*InDirectory, [&Files](const TCHAR* FilenameOrDirectory, bool bIsDirectory)
		{
			if (!bIsDirectory)
			{
				Files.Add(FilenameOrDirectory);
			}
			return true;
		});
		return Files;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialFunctionCallRefreshKeepsCurrentNodeTest,
	"System.Engine.Materials.TranslationSharedState.FunctionCallRefreshKeepsCurrentNode",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialFunctionCallRefreshKeepsCurrentNodeTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialTranslationSharedStateTests;

	TStrongObjectPtr<UMaterialFunction> Function(NewObject<UMaterialFunction>(GetTransientPackage(), NAME_None, RF_Transient));
	UMaterialExpressionFunctionInput* Input = UE::MaterialTranslationSharedStateTests::AddFunctionExpression<UMaterialExpressionFunctionInput>(*Function);
	Input->InputName = TEXT("InValue");
	Input->InputType = FunctionInput_Scalar;
	Input->ConditionallyGenerateId(true);
	AddFunctionOutput(*Function, TEXT("Result"), Input);

	TStrongObjectPtr<UMaterial> Material(NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient));
	UMaterialExpressionConstant* Constant = AddMaterialExpression<UMaterialExpressionConstant>(*Material);
	UMaterialExpressionMaterialFunctionCall* Call = AddMaterialExpression<UMaterialExpressionMaterialFunctionCall>(*Material);
	Call->SetMaterialFunction(Function.Get());
	if (!TestEqual(TEXT("Function call inputs"), Call->FunctionInputs.Num(), 1) || !TestEqual(TEXT("Function call outputs"), Call->FunctionOutputs.Num(), 1))
	{
		return false;
	}
	Call->FunctionInputs[0].Input.Connect(0, Constant);
	Material->GetEditorOnlyData()->Roughness.Connect(0, Call);

	// A refresh of a node that already matches its function must leave the node's arrays where they are: other
	// translations read them through the shared function or material.
	const FFunctionExpressionInput* InputsData = Call->FunctionInputs.GetData();
	const FFunctionExpressionOutput* FunctionOutputsData = Call->FunctionOutputs.GetData();

	Call->UpdateFromFunctionResource();

	TestTrue(TEXT("Refreshing an up to date call node keeps its FunctionInputs array"), Call->FunctionInputs.GetData() == InputsData);
	TestTrue(TEXT("Refreshing an up to date call node keeps its FunctionOutputs array"), Call->FunctionOutputs.GetData() == FunctionOutputsData);
	TestTrue(TEXT("Refreshing an up to date call node keeps its input connection"), Call->FunctionInputs.Num() == 1 && Call->FunctionInputs[0].Input.Expression == Constant);

	// A function input renamed in case only is a change: the node displays the name.
	Input->InputName = TEXT("invalue");
	Call->UpdateFromFunctionResource();
	TestTrue(TEXT("The call node takes the new spelling of a function input renamed in case only"), Call->FunctionInputs.Num() == 1 && IsSpelled(Call->FunctionInputs[0].Input.InputName, TEXT("invalue")));

	// A node that differs from its function is brought up to date.
	AddFunctionOutput(*Function, TEXT("Second"), Input);
	Call->UpdateFromFunctionResource();

	TestEqual(TEXT("Function call outputs after the function gained one"), Call->FunctionOutputs.Num(), 2);
	TestEqual(TEXT("Expression outputs after the function gained one"), Call->Outputs.Num(), 2);
	TestTrue(TEXT("The input connection survives the function change"), Call->FunctionInputs.Num() == 1 && Call->FunctionInputs[0].Input.Expression == Constant);
	// The function orders its outputs itself, so the connection is identified by the output it reaches, not by its index.
	const FScalarMaterialInput& Roughness = Material->GetEditorOnlyData()->Roughness;
	TestTrue(TEXT("The material's connection to the call survives the function change"),
		Roughness.Expression == Call
		&& Call->FunctionOutputs.IsValidIndex(Roughness.OutputIndex)
		&& Call->FunctionOutputs[Roughness.OutputIndex].ExpressionOutput
		&& Call->FunctionOutputs[Roughness.OutputIndex].ExpressionOutput->OutputName == FName(TEXT("Result")));

	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialExpressionOutputGettersTest,
	"System.Engine.Materials.TranslationSharedState.OutputGetters",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialExpressionOutputGettersTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialTranslationSharedStateTests;

	TStrongObjectPtr<UMaterial> Material(NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient));

	// The getters derive Outputs from other members on every call. These checks cover what they return. A call on
	// current outputs writes nothing, which a test cannot observe: the array holds the same values either way.

	// Dynamic parameter: output names follow ParamNames, including a write that sent no edit notification.
	{
		UMaterialExpressionDynamicParameter* DynamicParameter = AddMaterialExpression<UMaterialExpressionDynamicParameter>(*Material);
		const TArray<FExpressionOutput> Before = DynamicParameter->GetOutputs();

		TestTrue(TEXT("Dynamic parameter outputs are stable across calls"), AreSameOutputs(Before, DynamicParameter->GetOutputs()));

		if (TestTrue(TEXT("Dynamic parameter has parameter names"), DynamicParameter->ParamNames.Num() > 0))
		{
			DynamicParameter->ParamNames[0] = TEXT("Renamed");
			TestEqual(TEXT("Dynamic parameter output follows a renamed parameter"), DynamicParameter->GetOutputs()[0].OutputName, FName(TEXT("Renamed")));

			DynamicParameter->ParamNames[0] = TEXT("renamed");
			TestTrue(TEXT("Dynamic parameter output follows a parameter renamed in case only"), IsSpelled(DynamicParameter->GetOutputs()[0].OutputName, TEXT("renamed")));

			DynamicParameter->ParamNames.Reset();
			TestNotEqual(TEXT("Dynamic parameter output falls back to a default name"), DynamicParameter->GetOutputs()[0].OutputName, FName(TEXT("Renamed")));

			// Loading makes the output names current, without a call to the getter.
			DynamicParameter->ParamNames = { TEXT("Loaded") };
			DynamicParameter->PostLoad();
			TestTrue(TEXT("Dynamic parameter output is current after load"), IsSpelled(DynamicParameter->Outputs[0].OutputName, TEXT("Loaded")));
		}
	}

	// Convert: one output per entry of ConvertOutputs.
	{
		UMaterialExpressionConvert* Convert = AddMaterialExpression<UMaterialExpressionConvert>(*Material);
		Convert->ConvertOutputs.SetNum(2);
		const TArray<FExpressionOutput> Before = Convert->GetOutputs();

		TestEqual(TEXT("Convert outputs"), Before.Num(), 2);
		TestTrue(TEXT("Convert outputs are stable across calls"), AreSameOutputs(Before, Convert->GetOutputs()));

		Convert->ConvertOutputs.SetNum(3);
		TestEqual(TEXT("Convert outputs after adding one"), Convert->GetOutputs().Num(), 3);

		Convert->ConvertOutputs.SetNum(1);
		TestEqual(TEXT("Convert outputs after removing two"), Convert->GetOutputs().Num(), 1);
	}

	// Pin base and composite: one output per reroute pin with an expression, named after the pin.
	{
		UMaterialExpressionPinBase* PinBase = AddMaterialExpression<UMaterialExpressionPinBase>(*Material);
		PinBase->PinDirection = EGPD_Output;
		UMaterialExpressionComposite* Composite = AddMaterialExpression<UMaterialExpressionComposite>(*Material);
		Composite->OutputExpressions = PinBase;

		TestEqual(TEXT("Pin base outputs without pins"), PinBase->GetOutputs().Num(), 0);
		TestEqual(TEXT("Composite outputs without pins"), Composite->GetOutputs().Num(), 0);

		FCompositeReroute& Pin = PinBase->ReroutePins.AddDefaulted_GetRef();
		Pin.Name = TEXT("PinColor");
		Pin.Expression = AddMaterialExpression<UMaterialExpressionReroute>(*Material);

		const TArray<FExpressionOutput> PinBaseBefore = PinBase->GetOutputs();
		const TArray<FExpressionOutput> CompositeBefore = Composite->GetOutputs();
		TestTrue(TEXT("Pin base output is named after its pin"), PinBaseBefore.Num() == 1 && IsSpelled(PinBaseBefore[0].OutputName, TEXT("PinColor")));
		TestTrue(TEXT("Composite output is named after its pin"), CompositeBefore.Num() == 1 && IsSpelled(CompositeBefore[0].OutputName, TEXT("PinColor")));
		TestTrue(TEXT("Pin base outputs are stable across calls"), AreSameOutputs(PinBaseBefore, PinBase->GetOutputs()));
		TestTrue(TEXT("Composite outputs are stable across calls"), AreSameOutputs(CompositeBefore, Composite->GetOutputs()));

		PinBase->ReroutePins[0].Name = TEXT("pincolor");
		TestTrue(TEXT("Pin base output follows a pin renamed in case only"), PinBase->GetOutputs().Num() == 1 && IsSpelled(PinBase->GetOutputs()[0].OutputName, TEXT("pincolor")));
		PinBase->ReroutePins[0].Name = TEXT("PinColor");
		TestTrue(TEXT("Composite output follows a pin renamed in case only"), Composite->GetOutputs().Num() == 1 && IsSpelled(Composite->GetOutputs()[0].OutputName, TEXT("PinColor")));

		PinBase->ReroutePins.Reset();
		TestEqual(TEXT("Pin base outputs after removing the pin"), PinBase->GetOutputs().Num(), 0);
		TestEqual(TEXT("Composite outputs after removing the pin"), Composite->GetOutputs().Num(), 0);

		Composite->OutputExpressions = nullptr;
		TestEqual(TEXT("Composite outputs without output expressions"), Composite->GetOutputs().Num(), 0);
	}

	// Material cache: outputs follow the tag layout, the default one here.
	{
		UMaterialExpressionMaterialCache* MaterialCache = AddMaterialExpression<UMaterialExpressionMaterialCache>(*Material);
		MaterialCache->ConstructFromTag();
		const TArray<FExpressionOutput> Before = MaterialCache->GetOutputs();

		TestTrue(TEXT("Material cache has outputs"), Before.Num() > 0);
		TestTrue(TEXT("Material cache outputs are stable across calls"), AreSameOutputs(Before, MaterialCache->GetOutputs()));

		MaterialCache->Outputs.Reset();
		TestTrue(TEXT("Material cache outputs are derived again when they differ"), AreSameOutputs(Before, MaterialCache->GetOutputs()));

		// Loading makes the outputs current, without a call to the getter.
		MaterialCache->Outputs.Reset();
		MaterialCache->PostLoad();
		TestTrue(TEXT("Material cache outputs are current after load"), AreSameOutputs(Before, MaterialCache->Outputs));
	}

	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FShaderPlatformCachedIniValueConcurrentFirstGetTest,
	"System.Engine.Materials.TranslationSharedState.CachedIniValueConcurrentFirstGet",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FShaderPlatformCachedIniValueConcurrentFirstGetTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialTranslationSharedStateTests;

	const int32 NumCalls = 256;
	const EShaderPlatform OtherPlatform = FindOtherPlatformShaderPlatform();

	// A registered variable read for the running platform. Every first caller resolves the same variable, with or
	// without synchronization, so this half is a target for thread sanitizer runs and not a regression check.
	{
		static const TCHAR* VariableName = TEXT("r.Test.CachedIniValueConcurrentFirstGet.Registered");
		IConsoleVariable* Variable = IConsoleManager::Get().RegisterConsoleVariable(VariableName, 7, TEXT("Read by an automation test."), ECVF_Default);
		ON_SCOPE_EXIT
		{
			IConsoleManager::Get().UnregisterConsoleObject(Variable, false);
		};

		FShaderPlatformCachedIniValue<int32> ShaderPlatformValue(VariableName);
		FTargetPlatformCachedIniValue<int32> TargetPlatformValue(VariableName);
		TArray<int32> ShaderPlatformResults;
		TArray<int32> TargetPlatformResults;
		ShaderPlatformResults.SetNumZeroed(NumCalls);
		TargetPlatformResults.SetNumZeroed(NumCalls);

		ParallelFor(NumCalls, [&ShaderPlatformValue, &TargetPlatformValue, &ShaderPlatformResults, &TargetPlatformResults](int32 Index)
		{
			ShaderPlatformResults[Index] = ShaderPlatformValue.Get(GMaxRHIShaderPlatform);
			TargetPlatformResults[Index] = TargetPlatformValue.Get(GMaxRHIShaderPlatform);
		});

		const auto IsNotVariableValue = [](int32 Value)
		{
			return Value != 7;
		};
		TestTrue(TEXT("Every concurrent first Get by shader platform returns the variable's value"), !ShaderPlatformResults.ContainsByPredicate(IsNotVariableValue));
		TestTrue(TEXT("Every concurrent first Get by target platform returns the variable's value"), !TargetPlatformResults.ContainsByPredicate(IsNotVariableValue));

		// The first read for another platform loads that platform's configuration. Doing it here keeps that load, and
		// anything it logs, out of the concurrent section below.
		if (OtherPlatform != SP_NumPlatforms)
		{
			ShaderPlatformValue.Get(OtherPlatform);
		}
	}

	// A variable no module registered, read for another platform: the first callers create one placeholder between
	// them. The console manager logs a warning when a name is registered twice.
	if (OtherPlatform == SP_NumPlatforms)
	{
		AddWarning(TEXT("No shader platform of another target platform is available; the placeholder half of the test did not run."));
	}
	else
	{
		static const TCHAR* VariableName = TEXT("r.Test.CachedIniValueConcurrentFirstGet.Placeholder");
		if (!TestNull(TEXT("The placeholder variable is not registered before the test"), IConsoleManager::Get().FindConsoleVariable(VariableName, false)))
		{
			return false;
		}
		ON_SCOPE_EXIT
		{
			if (IConsoleVariable* Placeholder = IConsoleManager::Get().FindConsoleVariable(VariableName, false))
			{
				IConsoleManager::Get().UnregisterConsoleObject(Placeholder, false);
			}
		};

		// Two caches for one name, as two translation units with their own static would have.
		FShaderPlatformCachedIniValue<int32> FirstValue(VariableName);
		FShaderPlatformCachedIniValue<int32> SecondValue(VariableName);
		TArray<int32> Results;
		Results.Init(-1, NumCalls);
		TArray<uint32> ThreadIds;
		ThreadIds.SetNumZeroed(NumCalls);
		FLogLineCounter RegisteredAgainWarnings(FString::Printf(TEXT("named '%s' already exists but is being registered again"), VariableName));

		ParallelFor(NumCalls, [&FirstValue, &SecondValue, &Results, &ThreadIds, OtherPlatform](int32 Index)
		{
			ThreadIds[Index] = FPlatformTLS::GetCurrentThreadId();
			Results[Index] = (Index % 2 == 0) ? FirstValue.Get(OtherPlatform) : SecondValue.Get(OtherPlatform);
		});

		// Calls that all ran on one thread did not race for the registration.
		const auto IsOtherThread = [FirstThreadId = ThreadIds[0]](uint32 ThreadId)
		{
			return ThreadId != FirstThreadId;
		};
		if (!ThreadIds.ContainsByPredicate(IsOtherThread))
		{
			AddWarning(TEXT("Every first Get ran on one thread; concurrent registration of the placeholder was not exercised."));
		}

		const auto IsNotPlaceholderDefault = [](int32 Value)
		{
			return Value != 0;
		};
		TestTrue(TEXT("Every concurrent first Get for another platform returns the placeholder's default"), !Results.ContainsByPredicate(IsNotPlaceholderDefault));
		TestNotNull(TEXT("The placeholder variable is registered after the first Get"), IConsoleManager::Get().FindConsoleVariable(VariableName, false));
		TestEqual(TEXT("Times the placeholder variable was registered again"), RegisteredAgainWarnings.GetNumLines(), 0);
	}

	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialSourceTemplateReloadTest,
	"System.Engine.Materials.TranslationSharedState.SourceTemplateReload",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialSourceTemplateReloadTest::RunTest(const FString& Parameters)
{
	const EShaderPlatform ShaderPlatform = GMaxRHIShaderPlatform;
	FMaterialSourceTemplate& SourceTemplate = FMaterialSourceTemplate::Get();

	FStringTemplateResolver Resolver = SourceTemplate.BeginResolve(ShaderPlatform);
	const FStringTemplate* TemplateBefore = &Resolver.GetTemplate();
	const TCHAR* TextBefore = *TemplateBefore->GetTemplateString();
	if (!TestFalse(TEXT("The material template is loaded"), TemplateBefore->GetTemplateString().IsEmpty()))
	{
		return false;
	}

	// What the file watcher does when MaterialTemplate.ush changes on disk. The next access loads the file again.
	{
		FWriteScopeLock Lock{ SourceTemplate.RWLocks[ShaderPlatform] };
		SourceTemplate.bFileWatchInvalidation[ShaderPlatform] = true;
	}
	const TSharedRef<const FStringTemplate> TemplateAfter = SourceTemplate.GetTemplate(ShaderPlatform);

	// A translation on another thread can be part way through the resolver's template when the reload happens.
	TestTrue(TEXT("A reload publishes a new template"), &TemplateAfter.Get() != TemplateBefore);
	TestFalse(TEXT("The reloaded template has text"), TemplateAfter->GetTemplateString().IsEmpty());
	TestTrue(TEXT("A reload leaves the text of the resolver's template in place"), *Resolver.GetTemplate().GetTemplateString() == TextBefore);
	TestFalse(TEXT("The resolver still resolves its template"), Resolver.Finalize().IsEmpty());

	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationDebugDumpFilesTest,
	"System.Engine.Materials.TranslationSharedState.DebugDumpFiles",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationDebugDumpFilesTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialTranslationSharedStateTests;

	IConsoleVariable* DumpGraphVariable = IConsoleManager::Get().FindConsoleVariable(TEXT("r.Material.Translator.EnableDumpIRGraph"));
	IConsoleVariable* DumpTextVariable = IConsoleManager::Get().FindConsoleVariable(TEXT("r.Material.Translator.DebugDump"));
	if (!TestNotNull(TEXT("r.Material.Translator.EnableDumpIRGraph exists"), DumpGraphVariable)
		|| !TestNotNull(TEXT("r.Material.Translator.DebugDump exists"), DumpTextVariable))
	{
		return false;
	}
	const TGuardConsoleVariable<bool> DumpGraph(DumpGraphVariable, true);
	const TGuardConsoleVariable<int32> DumpText(DumpTextVariable, 1);

	// The translator writes its debug dumps here. A file that appears during the test is one of its own, and is deleted at the end.
	const FString DumpDirectory = FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("Materials"));
	TSet<FString> KnownFiles = FindFilesInDirectory(DumpDirectory);
	TArray<FString> WrittenFiles;
	ON_SCOPE_EXIT
	{
		for (const FString& File : WrittenFiles)
		{
			IFileManager::Get().Delete(*File);
		}
	};

	// Translates, and returns how many files the translation added to the dump directory.
	const auto TranslateAndCountNewFiles = [this, &DumpDirectory, &KnownFiles, &WrittenFiles](const TCHAR* What, UMaterial& Material, EShaderPlatform ShaderPlatform, EMaterialQualityLevel::Type QualityLevel)
	{
		const TArray<FString> Errors = TranslateForTarget(Material, ShaderPlatform, QualityLevel);
		if (!Errors.IsEmpty())
		{
			AddError(FString::Printf(TEXT("The translation of %s failed: %s"), What, *FString::Join(Errors, TEXT(" | "))));
		}

		int32 NumNewFiles = 0;
		for (const FString& File : FindFilesInDirectory(DumpDirectory))
		{
			bool bIsKnown = false;
			KnownFiles.Add(File, &bIsKnown);
			if (!bIsKnown)
			{
				WrittenFiles.Add(File);
				++NumNewFiles;
			}
		}
		return NumNewFiles;
	};

	// The packages are named for this run, so that a file an earlier run left behind does not have one of this run's names.
	const FString RunName = FGuid::NewGuid().ToString();
	const auto NewMaterialInOwnPackage = [&RunName](const TCHAR* PackageSuffix, const FString& MaterialName)
	{
		UPackage* Package = NewObject<UPackage>(nullptr, *FString::Printf(TEXT("/Temp/MaterialTranslationDebugDumpFiles_%s_%s"), *RunName, PackageSuffix), RF_Transient);
		TStrongObjectPtr<UMaterial> Material(NewObject<UMaterial>(Package, *MaterialName, RF_Transient));
		Material->UpdateCachedExpressionData();
		return Material;
	};
	const TStrongObjectPtr<UMaterial> Material = NewMaterialInOwnPackage(TEXT("A"), TEXT("M_DebugDumpFiles"));
	const TStrongObjectPtr<UMaterial> SameNameMaterial = NewMaterialInOwnPackage(TEXT("B"), TEXT("M_DebugDumpFiles"));
	// A name longer than a file name can be.
	const TStrongObjectPtr<UMaterial> LongNameMaterial = NewMaterialInOwnPackage(TEXT("C"), FString::ChrN(300, TEXT('M')));

	const EShaderPlatform ShaderPlatform = GMaxRHIShaderPlatform;
	const EShaderPlatform OtherShaderPlatform = ShaderPlatform == SP_PCD3D_SM6 ? SP_PCD3D_SM5 : SP_PCD3D_SM6;

	// Two translations that can run at the same time must not write the same file, so each of these adds as many files as the first.
	const int32 NumFilesPerTranslation = TranslateAndCountNewFiles(TEXT("a material"), *Material, ShaderPlatform, EMaterialQualityLevel::High);
	TestTrue(TEXT("A translation writes debug dump files"), NumFilesPerTranslation > 0);
	TestEqual(TEXT("Files added by a material of the same name in another package"),
		TranslateAndCountNewFiles(TEXT("a material of the same name in another package"), *SameNameMaterial, ShaderPlatform, EMaterialQualityLevel::High), NumFilesPerTranslation);
	TestEqual(TEXT("Files added by a translation for another quality level"),
		TranslateAndCountNewFiles(TEXT("a material for another quality level"), *Material, ShaderPlatform, EMaterialQualityLevel::Low), NumFilesPerTranslation);
	TestEqual(TEXT("Files added by a translation for another shader platform"),
		TranslateAndCountNewFiles(TEXT("a material for another shader platform"), *Material, OtherShaderPlatform, EMaterialQualityLevel::High), NumFilesPerTranslation);
	TestEqual(TEXT("Files added by a material with a long name"),
		TranslateAndCountNewFiles(TEXT("a material with a long name"), *LongNameMaterial, ShaderPlatform, EMaterialQualityLevel::High), NumFilesPerTranslation);

	return !HasAnyErrors();
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
