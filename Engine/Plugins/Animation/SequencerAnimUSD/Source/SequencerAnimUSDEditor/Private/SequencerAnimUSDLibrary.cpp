// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "SequencerAnimUSDLibrary.h"

#include "Algo/AllOf.h"
#include "Blueprint/ScriptExceptionCapture.h"
#include "LevelSequence.h"
#include "SequencerAnimUSDLog.h"
#include "SequencerAsyncEvaluation.h"
#include "SequencerScriptingAccess.h"
#include "Templates/Function.h"
#include "ToolsetCore/ToolsetPermissionProvider.h"
#include "UObject/StrongObjectPtr.h"
#include "USDAnimControlNameMap.h"
#include "USDAnimExporter.h"
#include "USDAnimImporter.h"
#include "USDAnimReader.h"
#include "USDAnimValidator.h"

namespace UE::SequencerAnimUSD::LibraryPrivate
{
	/** True when the binding proxy belongs to the sequence; warns and returns false otherwise. */
	bool IsBindingOfSequence(const FMovieSceneBindingProxy& Binding, ULevelSequence* LevelSequence, const TCHAR* Operation)
	{
		if (Binding.Sequence == LevelSequence)
		{
			return true;
		}
		UE_LOGF(LogSequencerAnimUSD, Warning, "%ls: binding %ls belongs to %ls, not to %ls, so it's left out", Operation, *Binding.BindingID.ToString(),
			*GetNameSafe(Binding.Sequence), *GetNameSafe(LevelSequence));
		return false;
	}

	FExportRequest MakeExportRequest(UWorld* World, ULevelSequence* LevelSequence, const TArray<FMovieSceneBindingProxy>& Bindings, const FUSDAnimExportOptions& Options)
	{
		FExportRequest Request;
		Request.World = World;
		Request.Sequence = LevelSequence;
		Request.Options = Options;
		for (const FMovieSceneBindingProxy& Binding : Bindings)
		{
			if (IsBindingOfSequence(Binding, LevelSequence, TEXT("Export")))
			{
				Request.Bindings.Add(Binding.BindingID);
			}
		}
		return Request;
	}

	FImportRequest MakeImportRequest(UWorld* World, ULevelSequence* LevelSequence, const TArray<FMovieSceneBindingProxy>& TargetBindings,
		const TArray<FUSDAnimCharacterTarget>& CharacterTargets, const FUSDAnimImportOptions& Options)
	{
		FImportRequest Request;
		Request.World = World;
		Request.Sequence = LevelSequence;
		Request.Options = Options;
		for (const FMovieSceneBindingProxy& Binding : TargetBindings)
		{
			if (IsBindingOfSequence(Binding, LevelSequence, TEXT("Import")))
			{
				Request.TargetBindings.Add(Binding.BindingID);
			}
		}
		for (const FUSDAnimCharacterTarget& Target : CharacterTargets)
		{
			// An invalid binding leaves the character out
			if (!Target.Binding.BindingID.IsValid() || IsBindingOfSequence(Target.Binding, LevelSequence, TEXT("Import")))
			{
				Request.CharacterTargets.Add(Target.FileCharacterIndex, Target.Binding.BindingID);
			}
		}
		return Request;
	}

	/** Fills OutError and returns false when the sequence is null, hidden from scripting, or read-only while bRequireWritable is set. */
	bool IsSequenceUsable(const ULevelSequence* LevelSequence, bool bRequireWritable, const TCHAR* FunctionName, FString& OutError)
	{
		if (!LevelSequence)
		{
			OutError = FString::Printf(TEXT("%s: The level sequence is null"), FunctionName);
			return false;
		}
		FString AccessError;
		if (!UE::SequencerScripting::IsObjectAccessibleForScripting(LevelSequence, bRequireWritable, AccessError))
		{
			OutError = FString::Printf(TEXT("%s: %s"), FunctionName, *AccessError);
			return false;
		}
		return true;
	}

	/** IsSequenceUsable, raising its error. */
	bool CheckSequence(const ULevelSequence* LevelSequence, bool bRequireWritable, const TCHAR* FunctionName)
	{
		FString Error;
		if (IsSequenceUsable(LevelSequence, bRequireWritable, FunctionName, Error))
		{
			return true;
		}
		UE::SequencerScripting::RaiseScriptingChannelError(Error);
		return false;
	}

	/** The result's errors, one per line, each after the function's name. */
	FString GetErrors(const TCHAR* FunctionName, const FUSDAnimResult& Result)
	{
		TArray<FString> Lines;
		for (const FString& Error : Result.Messages.Errors)
		{
			Lines.Add(FString::Printf(TEXT("%s: %s"), FunctionName, *Error));
		}
		if (Lines.IsEmpty())
		{
			Lines.Add(FString::Printf(TEXT("%s: The operation failed"), FunctionName));
		}
		return FString::Join(Lines, TEXT("\n"));
	}

	/**
	 * Runs Work in a script frame, capturing the script errors that library calls inside it raise, and adds them to the result's
	 * warnings: the work already handles those failures, and the caller gets the result.
	 */
	FUSDAnimResult RunCapturingNestedErrors(TFunctionRef<FUSDAnimResult()> Work)
	{
		FUSDAnimResult Result;
		FScopedScriptExceptionCapture Capture;
		FScopedScriptExceptionCapture::CallWithinScriptContext([&Result, Work]()
		{
			Result = Work();
		});
		Capture.StopCapturing();
		TArray<FString> Errors;
		Capture.GetCapturedMessage().ParseIntoArrayLines(Errors);
		Result.Messages.Warnings.Append(Errors);
		return Result;
	}

	/** Logs the result's warnings and notes, raises its errors when it failed, and returns it. */
	FUSDAnimResult LogAndRaise(const TCHAR* FunctionName, const TCHAR* Operation, const FUSDAnimResult& Result)
	{
		LogResult(Operation, Result, false);
		if (!Result.bSuccess)
		{
			UE::SequencerScripting::RaiseScriptingChannelError(GetErrors(FunctionName, Result));
		}
		return Result;
	}

	/** Strong references to the inputs of a deferred call, leaving out null ones. */
	TArray<TStrongObjectPtr<UObject>> KeepAlive(std::initializer_list<UObject*> Objects)
	{
		TArray<TStrongObjectPtr<UObject>> Inputs;
		for (UObject* Object : Objects)
		{
			if (Object)
			{
				Inputs.Emplace(Object);
			}
		}
		return Inputs;
	}

	/**
	 * After a world tick, runs Work unless one of its inputs was destroyed. Completes Result with what Work returns after the
	 * next world tick, or fails it with Work's errors.
	 */
	void RunAfterWorldTick(USequencerAnimUSDAsyncResult* Result, const TCHAR* FunctionName, const TCHAR* Operation, TArray<TStrongObjectPtr<UObject>>&& Inputs,
		TUniqueFunction<FUSDAnimResult()>&& Work)
	{
		UE::Sequencer::AfterWorldTick(Result, [Result, FunctionName, Operation, Inputs = MoveTemp(Inputs), Work = MoveTemp(Work)]() mutable -> UE::Sequencer::FAsyncCompletion
		{
			const bool bInputsAlive = Algo::AllOf(Inputs, [](const TStrongObjectPtr<UObject>& Input)
			{
				return IsValid(Input.Get());
			});
			if (!bInputsAlive)
			{
				return [Result, FunctionName]()
				{
					Result->SetError(FString::Printf(TEXT("%s: An input was destroyed before the operation ran"), FunctionName));
				};
			}
			FUSDAnimResult WorkResult = RunCapturingNestedErrors(Work);
			LogResult(Operation, WorkResult, false);
			if (!WorkResult.bSuccess)
			{
				return [Result, Error = GetErrors(FunctionName, WorkResult)]()
				{
					Result->SetError(Error);
				};
			}
			return [Result, WorkResult = MoveTemp(WorkResult)]() mutable
			{
				UE::Sequencer::AfterWorldTick(Result, [Result, WorkResult = MoveTemp(WorkResult)]() mutable -> UE::Sequencer::FAsyncCompletion
				{
					return [Result, WorkResult = MoveTemp(WorkResult)]()
					{
						Result->SetValue(WorkResult);
					};
				});
			};
		});
	}
}

FUSDAnimResult USequencerAnimUSDLibrary::ExportAnimToUSD(UWorld* World, ULevelSequence* LevelSequence, const TArray<FMovieSceneBindingProxy>& Bindings, const FString& FilePath, const FUSDAnimExportOptions& Options)
{
	using namespace UE::SequencerAnimUSD;
	static const TCHAR* FunctionName = TEXT("ExportAnimToUSD");
	if (!LibraryPrivate::CheckSequence(LevelSequence, false, FunctionName))
	{
		return FUSDAnimResult();
	}
	const FExportRequest Request = LibraryPrivate::MakeExportRequest(World, LevelSequence, Bindings, Options);
	return LibraryPrivate::LogAndRaise(FunctionName, TEXT("Export"), LibraryPrivate::RunCapturingNestedErrors([&Request, &FilePath]()
	{
		return ExportToFile(Request, FilePath);
	}));
}

USequencerAnimUSDAsyncResult* USequencerAnimUSDLibrary::ExportAnimToUSDAsync(UWorld* World, ULevelSequence* LevelSequence, const TArray<FMovieSceneBindingProxy>& Bindings, const FString& FilePath, const FUSDAnimExportOptions& Options)
{
	using namespace UE::SequencerAnimUSD;
	static const TCHAR* FunctionName = TEXT("ExportAnimToUSDAsync");
	USequencerAnimUSDAsyncResult* Result = NewObject<USequencerAnimUSDAsyncResult>();
	FString Error;
	if (!LibraryPrivate::IsSequenceUsable(LevelSequence, false, FunctionName, Error))
	{
		Result->SetError(Error);
		return Result;
	}
	LibraryPrivate::RunAfterWorldTick(Result, FunctionName, TEXT("Export"), LibraryPrivate::KeepAlive({ World, LevelSequence }),
		[Request = LibraryPrivate::MakeExportRequest(World, LevelSequence, Bindings, Options), FilePath]()
		{
			return ExportToFile(Request, FilePath);
		});
	return Result;
}

FUSDAnimResult USequencerAnimUSDLibrary::ImportAnimFromUSD(UWorld* World, ULevelSequence* LevelSequence, const TArray<FMovieSceneBindingProxy>& TargetBindings,
	const TArray<FUSDAnimCharacterTarget>& CharacterTargets, const FString& FilePath, const FUSDAnimImportOptions& Options)
{
	using namespace UE::SequencerAnimUSD;
	static const TCHAR* FunctionName = TEXT("ImportAnimFromUSD");
	if (!LibraryPrivate::CheckSequence(LevelSequence, true, FunctionName))
	{
		return FUSDAnimResult();
	}
	const FImportRequest Request = LibraryPrivate::MakeImportRequest(World, LevelSequence, TargetBindings, CharacterTargets, Options);
	return LibraryPrivate::LogAndRaise(FunctionName, TEXT("Import"), LibraryPrivate::RunCapturingNestedErrors([&Request, &FilePath]()
	{
		return ImportFromFile(Request, FilePath);
	}));
}

USequencerAnimUSDAsyncResult* USequencerAnimUSDLibrary::ImportAnimFromUSDAsync(UWorld* World, ULevelSequence* LevelSequence, const TArray<FMovieSceneBindingProxy>& TargetBindings,
	const TArray<FUSDAnimCharacterTarget>& CharacterTargets, const FString& FilePath, const FUSDAnimImportOptions& Options)
{
	using namespace UE::SequencerAnimUSD;
	static const TCHAR* FunctionName = TEXT("ImportAnimFromUSDAsync");
	USequencerAnimUSDAsyncResult* Result = NewObject<USequencerAnimUSDAsyncResult>();
	FString Error;
	if (!LibraryPrivate::IsSequenceUsable(LevelSequence, true, FunctionName, Error))
	{
		Result->SetError(Error);
		return Result;
	}
	LibraryPrivate::RunAfterWorldTick(Result, FunctionName, TEXT("Import"), LibraryPrivate::KeepAlive({ World, LevelSequence }),
		[Request = LibraryPrivate::MakeImportRequest(World, LevelSequence, TargetBindings, CharacterTargets, Options), FilePath]()
		{
			return ImportFromFile(Request, FilePath);
		});
	return Result;
}

FUSDAnimResult USequencerAnimUSDLibrary::PreviewUSDAnimImport(UWorld* World, ULevelSequence* LevelSequence, const TArray<FMovieSceneBindingProxy>& TargetBindings,
	const TArray<FUSDAnimCharacterTarget>& CharacterTargets, const FString& FilePath, const FUSDAnimImportOptions& Options)
{
	using namespace UE::SequencerAnimUSD;
	static const TCHAR* FunctionName = TEXT("PreviewUSDAnimImport");
	if (!LibraryPrivate::CheckSequence(LevelSequence, false, FunctionName))
	{
		return FUSDAnimResult();
	}
	FImportRequest Request = LibraryPrivate::MakeImportRequest(World, LevelSequence, TargetBindings, CharacterTargets, Options);
	Request.bPreviewOnly = true;
	return LibraryPrivate::LogAndRaise(FunctionName, TEXT("Import preview"), LibraryPrivate::RunCapturingNestedErrors([&Request, &FilePath]()
	{
		return ImportFromFile(Request, FilePath);
	}));
}

FUSDAnimHeader USequencerAnimUSDLibrary::ReadUSDAnimHeader(const FString& FilePath)
{
	using namespace UE::SequencerAnimUSD;
	FUSDAnimResult Result;
	Result.FilePath = FilePath;
	Result.bSuccess = ReadHeader(FilePath, Result.Header, Result.Messages);
	return LibraryPrivate::LogAndRaise(TEXT("ReadUSDAnimHeader"), TEXT("Read header"), Result).Header;
}

FUSDAnimMessages USequencerAnimUSDLibrary::ValidateUSDAnimFile(const FString& FilePath)
{
	using namespace UE::SequencerAnimUSD;
	FUSDAnimResult Result;
	Result.FilePath = FilePath;
	Result.bSuccess = ValidateFile(FilePath, Result.Messages);
	if (!Result.bSuccess)
	{
		UE::SequencerScripting::RaiseScriptingChannelError(LibraryPrivate::GetErrors(TEXT("ValidateUSDAnimFile"), Result));
	}
	return Result.Messages;
}

TMap<FName, FName> USequencerAnimUSDLibrary::LoadUSDAnimControlNameMap(const FString& FilePath)
{
	using namespace UE::SequencerAnimUSD;
	FUSDAnimResult Result;
	Result.FilePath = FilePath;
	TMap<FName, FName> Map;
	Result.bSuccess = ReadControlNameMap(FilePath, Map, Result.Messages);
	LibraryPrivate::LogAndRaise(TEXT("LoadUSDAnimControlNameMap"), TEXT("Load control name map"), Result);
	return Map;
}

void USequencerAnimUSDLibrary::SaveUSDAnimControlNameMap(const FString& FilePath, const TMap<FName, FName>& Map)
{
	using namespace UE::SequencerAnimUSD;
	FUSDAnimResult Result;
	Result.FilePath = FilePath;
	Result.bSuccess = WriteControlNameMap(FilePath, Map, Result.Messages);
	LibraryPrivate::LogAndRaise(TEXT("SaveUSDAnimControlNameMap"), TEXT("Save control name map"), Result);
}

bool USequencerAnimUSDLibrary::IsToolsetHidden_Implementation(const TScriptInterface<IToolsetPermissionProvider>& Provider) const
{
	return Provider.GetInterface() && Provider->IsRestricted();
}
