// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// VerseTestIncremental: a persistent console host for the Verse compiler front end.

#include "Compiler/AccessLevelQueries.h"
#include "Compiler/AttributeArgumentQueries.h"
#include "Compiler/AttributeValidationQueries.h"
#include "Compiler/AvailableQueries.h"
#include "Compiler/BuildQueries.h"
#include "Compiler/BuiltInQueries.h"
#include "Compiler/CompatConstraintQueries.h"
#include "Compiler/ConcreteQueries.h"
#include "Compiler/DataDefinitionQueries.h"
#include "Compiler/DeclarationQueries.h"
#include "Compiler/DefinitionTypeQueries.h"
#include "Compiler/DesugarQueries.h"
#include "Compiler/DigestQueries.h"
#include "Compiler/FilterQueries.h"
#include "Compiler/FunctionSignatureQueries.h"
#include "Compiler/GlitchQueries.h"
#include "Compiler/GlitchRecord.h"
#include "Compiler/IdentifierQueries.h"
#include "Compiler/LegacyBuild.h"
#include "Compiler/LookupQueries.h"
#include "Compiler/OverrideLinkQueries.h"
#include "Compiler/ParseQueries.h"
#include "Compiler/ProjectQueries.h"
#include "Compiler/ScopeQueries.h"
#include "Compiler/SpecifierQueries.h"
#include "Compiler/TypeDeclarationQueries.h"
#include "Compiler/TypeDumpText.h"
#include "Compiler/TypeExpressionQueries.h"
#include "Compiler/TypeQueries.h"
#include "Compiler/TypeRelations.h"
#include "Compiler/TypeScopeQueries.h"
#include "Compiler/UnionQueries.h"
#include "Compiler/UsingQueries.h"
#include "NessCtti.h"
#include "QueryEngine/FileQueries.h"
#include "QueryEngine/OffsetPtr.h"
#include "QueryEngine/PackedDataTest.h"
#include "QueryEngine/QueryArguments.h"
#include "QueryEngine/QueryContext.h"
#include "QueryEngine/QueryHandle.h"
#include "QueryEngine/QueryRegistry.h"
#include "QueryEngine/QuerySessionImpl.h"
#include "QueryFileSystemImpl.h"
#include "TestScript/AssertOverrideQueries.h"
#include "TestScript/LegacyVerseTestScriptCmd.h"
#include "TestScript/TestScriptQueries.h"
#include "TestScript/TestScriptResult.h"

#include "AutoRTFM/Defines.h"
#include "Containers/Array.h"
#include "Containers/StringConv.h"
#include "Containers/StringView.h"
#include "Containers/UnrealString.h"
#include "CoreGlobals.h"
#include "HAL/Event.h"
#include "HAL/FileManager.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformMemory.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformOutputDevices.h"
#include "HAL/UnrealMemory.h"
#include "Logging/LogMacros.h"
#include "Misc/CString.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/OutputDeviceRedirector.h"
#include "Misc/OutputDeviceStdOut.h"
#include "Misc/Paths.h"
#include "Misc/Parse.h"
#include "Misc/StringBuilder.h"
#include "Misc/ScopeExit.h"
#include "Modules/Boilerplate/ModuleBoilerplate.h"
#include "Modules/ModuleManager.h"
#include "ProfilingDebugging/TraceAuxiliary.h"

#include "uLang/Common/Common.h"
#include "uLang/Common/Text/FilePathUtils.h"
#include "uLang/Common/Text/UTF8String.h"
#include "uLang/HostServices/CmdLineUtils.h"
#include "uLang/HostServices/CoreHelpers.h" // for DefaultAssertHandler()
#include "Compiler/Legacy/Diagnostics/Glitch.h"
#include "Compiler/Legacy/HostServices/FileSystem.h"
#include "Compiler/Legacy/Parser/ParserPass.h"
#include "Compiler/Legacy/SemanticAnalyzer/SemanticAnalyzerPass.h"
#include "Compiler/Legacy/Semantics/Expression.h"
#include "Compiler/Legacy/Semantics/SemanticProgram.h"
#include "Compiler/Legacy/SourceProject/PackageRole.h"
#include "Compiler/Legacy/SourceProject/SourceFileProject.h"
#include "Compiler/Legacy/SourceProject/SourceProject.h"
#include "Compiler/Legacy/SourceProject/VerseScope.h"
#include "Compiler/Legacy/SourceProject/VerseVersion.h"
#include "Compiler/Legacy/Toolchain/CommandLine.h"
#include "Compiler/Legacy/Toolchain/ProgramBuildManager.h"

#include <stdio.h>

DEFINE_LOG_CATEGORY_STATIC(LogVerseTestIncremental, Display, All);

// One `build` command: the result it got, and what the session did to get it. Not part of any query's output.
struct FBuildCommand
{
	FBuildRecord Record;
	FFileSystemCounters FileSystem;
	FQueryCounters Queries;
};

// Reflected for Ness so that it can be held in a typed slot.
struct FReadRecord
{
	static constexpr bool bUsesPackedSerializer = true;

	bool bRead = false;
	int32 NumBytes = 0;
	FQueryHash ContentHash;
	FQueryHash ContentIdentity;
};
NESS_REFLECT_STRUCT(, FReadRecord, void, bRead, NumBytes, ContentHash, ContentIdentity);

// What `sema` prints of a type
struct FTypeText
{
	static constexpr bool bUsesPackedSerializer = true;

	FOffsetString Text;
};
NESS_REFLECT_STRUCT(, FTypeText, void, Text);

// The relations of two types as `semacompare` lists them: each "yes", "no" or "not handled: <what>"
struct FTypeRelationsText
{
	static constexpr bool bUsesPackedSerializer = true;

	FOffsetString Subtype;
	FOffsetString Supertype;
	FOffsetString Equivalent;
	FOffsetString Matches;

	// The two types have two instances of one parametric type with other arguments at one place (HasInstancePair)
	bool bInstancePair = false;
};
NESS_REFLECT_STRUCT(, FTypeRelationsText, void, Subtype, Supertype, Equivalent, Matches, bInstancePair);

// The join of the positive types and the meet of the negative types of two definitions as `semacompare` lists them: each the
// dump of the type or "not handled: <what>"
struct FTypeJoinMeetText
{
	static constexpr bool bUsesPackedSerializer = true;

	FOffsetString Join;
	FOffsetString Meet;

	// As FTypeRelationsText::bInstancePair
	bool bInstancePair = false;
};
NESS_REFLECT_STRUCT(, FTypeJoinMeetText, void, Join, Meet, bInstancePair);
// What a member of a class overrides, as `sema` prints it
struct FMemberOverridesText
{
	static constexpr bool bUsesPackedSerializer = true;

	// As GetOverriddenDefinition
	EOverrideLinkKind Kind = EOverrideLinkKind::None;

	// The definition it overrides, as GetDefinitionText. Empty unless Overrides.
	FOffsetString Overridden;
};
NESS_REFLECT_STRUCT(, FMemberOverridesText, void, Kind, Overridden);

// What a member of a class or an enumeration under a compat constraint root constrains, as `sema` prints it
struct FMemberConstrainsText
{
	static constexpr bool bUsesPackedSerializer = true;

	// As of ConstrainedDefinitionQuery
	EConstrainedDefinitionKind Kind = EConstrainedDefinitionKind::None;

	// The definition it constrains, as GetDefinitionText. Empty unless Definition.
	FOffsetString Constrained;
};
NESS_REFLECT_STRUCT(, FMemberConstrainsText, void, Kind, Constrained);

// Whether a lookup finds what a class has of a name, as `sema` prints it
struct FClassLookupKindText
{
	static constexpr bool bUsesPackedSerializer = true;

	// As GetClassOverrideLookupKind
	EIdentifierLookupKind Kind = EIdentifierLookupKind::Scope;
};
NESS_REFLECT_STRUCT(, FClassLookupKindText, void, Kind);

// What the compiler makes of a member of the source, as `sema` prints it
struct FDefinitionKindText
{
	static constexpr bool bUsesPackedSerializer = true;

	// As GetDefinitionKind: false where the kind is not stated
	bool bHasKind = false;
	EDefinitionKind Kind = EDefinitionKind::Data;

	// As ClassKindAsCString where GetClassMacroCall gives a macro: "class", "struct" or "interface". Else empty.
	FOffsetString ClassKind;

	// A definition of a scoped level, as `x := scoped{..}`
	bool bScopedLevel = false;
};
NESS_REFLECT_STRUCT(, FDefinitionKindText, void, bHasKind, Kind, ClassKind, bScopedLevel);

static bool ReadLine(FString& OutLine)
{
	TArray<ANSICHAR> Bytes;
	ANSICHAR Chunk[256];
	while (::fgets(Chunk, static_cast<int>(sizeof(Chunk)), stdin) != nullptr)
	{
		const int32 ChunkLength = FCStringAnsi::Strlen(Chunk);
		Bytes.Append(Chunk, ChunkLength);
		if (ChunkLength > 0 && Chunk[ChunkLength - 1] == '\n')
		{
			break;
		}
	}
	if (Bytes.IsEmpty())
	{
		return false;
	}

	const FUTF8ToTCHAR Converted(Bytes.GetData(), Bytes.Num());
	OutLine = FString(FStringView(Converted.Get(), Converted.Length()));
	OutLine.TrimEndInline();
	return true;
}

static FString ToFString(const uLang::CUTF8StringView& Text)
{
	const FUTF8ToTCHAR Converted(reinterpret_cast<const ANSICHAR*>(Text.Data()), Text.ByteLen());
	return FString(FStringView(Converted.Get(), Converted.Length()));
}

static uLang::CUTF8String ToUtf8String(const FString& Text)
{
	const FTCHARToUTF8 Converted(*Text);
	return uLang::CUTF8String(uLang::CUTF8StringView(reinterpret_cast<const char*>(Converted.Get()), static_cast<size_t>(Converted.Length())));
}

class FSession
{
public:
	explicit FSession(VerseLegacy::EVerseDialect Dialect)
		: FileSystem(uLang::TSRef<FQueryFileSystem>::New(uLang::TSRef<VerseLegacy::CFileSystem>::New()))
		, QuerySession(*FileSystem)
		, BuildHost{FileSystem, MakeBuildManager(), nullptr, Dialect}
	{
		check(GCurrentBuildHost == nullptr);
		GCurrentBuildHost = &BuildHost;
		FindSearchDirectories();
	}

	bool Execute(const FString& CommandText)
	{
		const FString Line = CommandText.TrimStartAndEnd();
		if (Line.IsEmpty())
		{
			return true;
		}

		int32 CommandLength = 0;
		while (CommandLength < Line.Len() && !FChar::IsWhitespace(Line[CommandLength]))
		{
			++CommandLength;
		}
		const FString Command = Line.Left(CommandLength);
		const FString Arguments = Line.Mid(CommandLength).TrimStartAndEnd();

		if (Command == TEXT("exit") || Command == TEXT("quit"))
		{
			return false;
		}
		else if (Command == TEXT("help") || Command == TEXT("?"))
		{
			PrintHelp();
		}
		else if (Command == TEXT("open"))
		{
			Open(Arguments.TrimQuotes());
		}
		else if (Command == TEXT("build"))
		{
			int32 Count = 1;
			if (!Arguments.IsEmpty())
			{
				Count = FCString::Atoi(*Arguments);
				if (Count < 1)
				{
					UE_LOGF(LogVerseTestIncremental, Display, "Usage: build [count], where count is 1 or more.");
					return true;
				}
			}
			for (int32 Iteration = 0; Iteration < Count; ++Iteration)
			{
				Build();
			}
		}
		else if (Command == TEXT("desugar"))
		{
			Desugar();
		}
		else if (Command == TEXT("glitchtime"))
		{
			GlitchTime(Arguments.TrimQuotes());
		}
		else if (Command == TEXT("memory"))
		{
			PrintMemory();
		}
		else if (Command == TEXT("handles"))
		{
			PrintHandles(false);
			PrintHandles(true);
		}
		else if (Command == TEXT("sema"))
		{
			Sema(Arguments.TrimQuotes());
		}
		else if (Command == TEXT("semacompare"))
		{
			SemaCompare(Arguments.TrimQuotes());
		}
		else if (Command == TEXT("legacybuild"))
		{
			BuildLegacy();
		}
		else if (Command == TEXT("legacyast"))
		{
			PrintLegacyAst(Arguments.TrimQuotes());
		}
		else if (Command == TEXT("read"))
		{
			Read(Arguments.TrimQuotes());
		}
		else if (Command == TEXT("overlay"))
		{
			Overlay(Arguments.TrimQuotes());
		}
		else if (Command == TEXT("test"))
		{
			if (Arguments == TEXT("-parse") || Arguments.StartsWith(TEXT("-parse ")))
			{
				Test(Arguments.Mid(6).TrimStartAndEnd().TrimQuotes(), /*bParseOnly =*/true);
			}
			else
			{
				Test(Arguments.TrimQuotes(), /*bParseOnly =*/false);
			}
		}
		else if (Command == TEXT("testcompare"))
		{
			FString ResultsPath;
			bool bSema = false;
			bool bIdentifiers = false;
			FString Path = Arguments;
			while (Path.StartsWith(TEXT("-sema")) || Path.StartsWith(TEXT("-idents")) || Path.StartsWith(TEXT("-results=")))
			{
				int32 OptionEnd = 0;
				while (OptionEnd < Path.Len() && !FChar::IsWhitespace(Path[OptionEnd]))
				{
					++OptionEnd;
				}
				if (Path.StartsWith(TEXT("-results=")))
				{
					ResultsPath = Path.Mid(9, OptionEnd - 9);
				}
				else if (Path.StartsWith(TEXT("-idents")))
				{
					bIdentifiers = true;
				}
				else
				{
					bSema = true;
				}
				Path = Path.Mid(OptionEnd).TrimStartAndEnd();
			}
			TestCompare(Path.TrimQuotes(), ResultsPath, bSema || bIdentifiers, bIdentifiers);
		}
		else if (Command == TEXT("files"))
		{
			PrintFiles();
		}
		else if (Command == TEXT("stats"))
		{
			PrintStats();
		}
		else if (Command == TEXT("queries"))
		{
			PrintQueriesByName();
		}
		else if (Command == TEXT("packtest"))
		{
			TArray<FString> Lines;
			RunPackedDataTest(Lines);
			RunPackedDataQueryTest(QuerySession, Lines);
			for (const FString& TestLine : Lines)
			{
				UE_LOGF(LogVerseTestIncremental, Display, "%ls", *TestLine);
			}
		}
		else
		{
			UE_LOGF(LogVerseTestIncremental, Display, "Unknown command `%ls`. Type `help` for the list of commands.", *Command);
		}
		return true;
	}

	bool Open(const FString& PathArgument)
	{
		FString Path = PathArgument;
		while (Path.EndsWith(TEXT("/")) || Path.EndsWith(TEXT("\\")))
		{
			Path.LeftChopInline(1);
		}

		if (Path.IsEmpty())
		{
			UE_LOGF(LogVerseTestIncremental, Display, "Usage: open <project>");
			PrintOpenHelp();
			return false;
		}

		// VerseLegacy::CSourceFileProject assumes an absolute path.
		TArray<FString> Candidates;
		const auto AddCandidatesFor = [&Candidates](const FString& FullPath)
		{
			if (FullPath.EndsWith(ProjectFileExtension))
			{
				Candidates.AddUnique(FullPath);
			}
			else
			{
				Candidates.AddUnique(FullPath + ProjectFileExtension);
				Candidates.AddUnique(FullPath / FPaths::GetCleanFilename(FullPath) + ProjectFileExtension);
			}
		};

		for (const FString& FullPath : GetSearchPaths(Path))
		{
			AddCandidatesFor(FullPath);
		}

		for (const FString& Candidate : Candidates)
		{
			if (FPaths::FileExists(Candidate))
			{
				ProjectFilePath = uLang::FilePathUtils::NormalizePath(ToUtf8String(Candidate));
				BuildHost.LastProject.Reset();
				LegacyBuild.Reset();
				FileSystem->ClearOverlay();
				UE_LOGF(LogVerseTestIncremental, Display, "Opened %s", ProjectFilePath.AsCString());
				return true;
			}
		}

		UE_LOGF(LogVerseTestIncremental, Display, "Could not find a project for `%ls`. Looked for:", *Path);
		for (const FString& Candidate : Candidates)
		{
			UE_LOGF(LogVerseTestIncremental, Display, "  %ls", *Candidate);
		}
		PrintOpenHelp();
		return false;
	}

	void PrintOpenHelp() const
	{
		const auto DirectoryOrNotFound = [](const FString& Directory) -> const TCHAR*
		{
			return Directory.IsEmpty() ? TEXT("(not found)") : *Directory;
		};
		UE_LOGF(LogVerseTestIncremental, Display, "A relative path is looked for in, in order:");
		UE_LOGF(LogVerseTestIncremental, Display, "  1. Test projects:    %ls", DirectoryOrNotFound(TestProjectsDirectory));
		UE_LOGF(LogVerseTestIncremental, Display, "  2. Workspace root:   %ls", DirectoryOrNotFound(RootDirectory));
		UE_LOGF(LogVerseTestIncremental, Display, "  3. Launch directory: %ls", DirectoryOrNotFound(LaunchDirectory));

		if (TestProjectsDirectory.IsEmpty())
		{
			return;
		}
		UE_LOGF(LogVerseTestIncremental, Display, "Test projects:");
		IFileManager::Get().IterateDirectory(*TestProjectsDirectory, [](const TCHAR* FilenameOrDirectory, bool bIsDirectory)
		{
			if (bIsDirectory)
			{
				const FString Name = FPaths::GetCleanFilename(FilenameOrDirectory);
				if (FPaths::FileExists(FString(FilenameOrDirectory) / Name + ProjectFileExtension))
				{
					UE_LOGF(LogVerseTestIncremental, Display, "  %ls", *Name);
				}
			}
			return true; // continue iteration
		});
	}

	bool HasProject() const { return ProjectFilePath.IsFilled(); }

	bool HasFailure() const
	{
		if (bDesugarFailed || bTestFailed || bLegacyBuildFailed || bSemaCompareFailed)
		{
			return true;
		}
		for (const FBuildCommand& Build : Builds)
		{
			if (!Build.Record.bSucceeded)
			{
				return true;
			}
		}
		return false;
	}

private:
	static constexpr const TCHAR* ProjectFileExtension = TEXT(".vproject");

	void FindSearchDirectories()
	{
		const FString CachedLaunchDirectory = FPaths::LaunchDir();
		LaunchDirectory = CachedLaunchDirectory.IsEmpty() ? FString() : FPaths::ConvertRelativePathToFull(CachedLaunchDirectory); // also normalizes the slashes
		RootDirectory = FPaths::ConvertRelativePathToFull(FPaths::RootDir());

		const FString Candidate = FPaths::ConvertRelativePathToFull(FPaths::EngineDir()) / TEXT("Source/Programs/VerseTestIncremental/TestProjects");
		if (FPaths::DirectoryExists(Candidate))
		{
			TestProjectsDirectory = Candidate;
		}
	}

	static uLang::TSRef<VerseLegacy::CProgramBuildManager> MakeBuildManager()
	{
		// Front end only: a parser and a semantic analyzer, and no assembler.
		const VerseLegacy::SBuildManagerParams Params = {
			._ToolchainOverrides{
				.Parser = uLang::TSPtr<VerseLegacy::IParserPass>(uLang::TSPtr<VerseLegacy::CParserPass>::New()),
				.SemanticAnalyzer = uLang::TSPtr<VerseLegacy::ISemanticAnalyzerPass>(uLang::TSPtr<VerseLegacy::CSemanticAnalyzerPass>::New())}};
		return uLang::TSRef<VerseLegacy::CProgramBuildManager>::New(Params);
	}

	// Starts a build. Hashes every file and directory an earlier build asked the hash of,
	// so that only the hash queries of those that changed run again.
	void BeginQuerySession()
	{
		TArray<FQueryHash> Changed;
		for (const FExternalQuery& Query : QuerySession.GetExternalQueries())
		{
			// Looked up here: no query is registered before the first BeginSession, and then there is none to check
			const FQueryHash FileHashQueryIdentity = QuerySession.FindQueryRegistration(&FileHashQuery).BaseIdentity;
			const FQueryHash DirectoryHashQueryIdentity = QuerySession.FindQueryRegistration(&DirectoryHashQuery).BaseIdentity;

			FQueryHash NewHash;
			if (Query.BaseIdentity == FileHashQueryIdentity)
			{
				TTuple<uLang::CUTF8String> Arguments;
				UnpackQueryArguments(Query.Arguments, Arguments);
				NewHash = HashFile(QuerySession.GetFileSystem(), Arguments.Get<0>());
			}
			else if (Query.BaseIdentity == DirectoryHashQueryIdentity)
			{
				TTuple<uLang::CUTF8String, bool> Arguments;
				UnpackQueryArguments(Query.Arguments, Arguments);
				NewHash = HashDirectory(QuerySession.GetFileSystem(), Arguments.Get<0>(), Arguments.Get<1>());
			}
			else
			{
				// Not one this host can check, so it runs again.
				Changed.Add(Query.Identity);
				continue;
			}

			TQueryHandle<FQueryHash> Output;
			Output.Identity = Query.OutputIdentity;
			if (NewHash != *Output.Get())
			{
				Changed.Add(Query.Identity);
			}
		}

		QuerySession.BeginSession(Changed);
	}

	void Build()
	{
		if (ProjectFilePath.IsEmpty())
		{
			UE_LOGF(LogVerseTestIncremental, Display, "No project is open. Use `open <project>` first.");
			return;
		}

		UE_LOGF(LogVerseTestIncremental, Display, "Build %d", Builds.Num() + 1);

		const FQueryCounters QueriesBefore = StartCountingQueries();
		const FFileSystemCounters FileSystemBefore = FileSystem->GetCounters();
		BeginQuerySession();
		const TQueryHandle<FBuildRecord> Handle = QuerySession.RequestQuery(&BuildQuery, ProjectFilePath);
		QuerySession.Execute(Handle);

		FBuildCommand Build;
		Build.Record = *Handle.Get();
		Build.FileSystem = FileSystem->GetCounters() - FileSystemBefore;
		Build.Queries = QuerySession.GetQueryCounters() - QueriesBefore;
		Builds.Add(Build);

		PrintBuild(Build.Record);
		PrintFileSystemCounters(Build.FileSystem);
		PrintQueryCounters(Build.Queries);
		UE_LOGF(LogVerseTestIncremental, Display, "  Content hash %ls", *LexToString(Handle.GetContentHash()));
		UE_LOGF(LogVerseTestIncremental, Display, "  Handle identity %ls", *LexToString(Handle.Identity));
	}

	void Desugar()
	{
		if (ProjectFilePath.IsEmpty())
		{
			UE_LOGF(LogVerseTestIncremental, Display, "No project is open. Use `open <project>` first.");
			return;
		}

		const FQueryCounters QueriesBefore = StartCountingQueries();
		const FFileSystemCounters FileSystemBefore = FileSystem->GetCounters();
		BeginQuerySession();
		const TQueryHandle<FBuildRecord> Handle = QuerySession.RequestQuery(&FSession::DesugarReportQuery, ProjectFilePath);
		QuerySession.Execute(Handle);

		const FBuildRecord& Record = *Handle.Get();
		bDesugarFailed |= !Record.bSucceeded;

		PrintBuild(Record);
		PrintFileSystemCounters(FileSystem->GetCounters() - FileSystemBefore);
		PrintQueryCounters(QuerySession.GetQueryCounters() - QueriesBefore);
		UE_LOGF(LogVerseTestIncremental, Display, "  Content hash %ls", *LexToString(Handle.GetContentHash()));
		UE_LOGF(LogVerseTestIncremental, Display, "  Handle identity %ls", *LexToString(Handle.Identity));

		// The same request the report query made, so nothing runs. After the counters, which it would add to.
		const TQueryHandle<FDesugaredProject> ProjectHandle = QuerySession.RequestQuery(&DesugarProjectQuery, ProjectFilePath);
		QuerySession.Execute(ProjectHandle);
		PrintDesugaredProject(*ProjectHandle.Get(), MakeBuildSettings().UploadedAtFNVersion);
	}

	// The glitches of every snippet of the package, or of every package: what a build has to analyze, and nothing printed
	// of it. Timed, for measuring the queries.
	void GlitchTime(const FString& PackageName)
	{
		if (ProjectFilePath.IsEmpty())
		{
			UE_LOGF(LogVerseTestIncremental, Display, "No project is open. Use `open <project>` first.");
			return;
		}

		const FQueryCounters QueriesBefore = StartCountingQueries();
		BeginQuerySession();
		const double Start = FPlatformTime::Seconds();
		const TQueryHandle<FDesugaredProject> ProjectHandle = QuerySession.RequestQuery(&DesugarProjectQuery, ProjectFilePath);

		TArray<TQueryHandle<FDesugaredPackage>> Packages;
		for (const TQueryHandle<FCompilationUnit>& Unit : ProjectHandle.Get()->CompilationUnits)
		{
			for (const FCompilationUnitPackage& UnitPackage : Unit.Get()->Packages)
			{
				Packages.Add(UnitPackage.Package);
			}
		}

		const uLang::CUTF8String Name = ToUtf8String(PackageName);
		for (const TQueryHandle<FDesugaredPackage>& Package : Packages)
		{
			if (!PackageName.IsEmpty() && Name != GetPackageName(Package))
			{
				continue;
			}

			const double PackageStart = FPlatformTime::Seconds();
			const FQueryCounters PackageBefore = QuerySession.GetQueryCounters();
			int32 NumSnippets = 0;
			int32 NumGlitches = QuerySession.RequestQuery(&PackageGlitchesQuery, ProjectHandle, Package).Get()->Glitches.Num();
			CountModuleGlitches(ProjectHandle, Package, Package.Get()->Settings.Get()->Settings._VersePath, Package.Get()->RootModule, NumSnippets, NumGlitches);
			UE_LOGF(LogVerseTestIncremental, Display, "  %.3f s  %s: %d snippets, %d glitches", FPlatformTime::Seconds() - PackageStart, GetPackageName(Package), NumSnippets, NumGlitches);
			PrintQueryCounters(QuerySession.GetQueryCounters() - PackageBefore);
		}

		UE_LOGF(LogVerseTestIncremental, Display, "  %.3f s  total", FPlatformTime::Seconds() - Start);
		PrintQueryCounters(QuerySession.GetQueryCounters() - QueriesBefore);
		PrintMemory();
	}

	void CountModuleGlitches(const TQueryHandle<FDesugaredProject>& ProjectHandle, const TQueryHandle<FDesugaredPackage>& PackageHandle, const uLang::CUTF8String& Path, const TQueryHandle<FDesugaredModule>& ModuleHandle, int32& NumSnippets, int32& NumGlitches)
	{
		const TQueryHandle<FModuleParts> PartsHandle = QuerySession.RequestQuery(&ModulePartsQuery, ProjectHandle, GetRootRole(*PackageHandle.Get()), Path);
		const bool bHasPart = PartsHandle.Get()->Parts.ContainsByPredicate([&PackageHandle, &ModuleHandle](const FModulePart& Part) { return Part.Package == PackageHandle && Part.Module == ModuleHandle; });
		if (!bHasPart)
		{
			return;
		}

		const FDesugaredModule* Module = ModuleHandle.Get();
		for (const TQueryHandle<FDesugaredSnippet>& SnippetHandle : Module->Snippets)
		{
			const TQueryHandle<FScope> ScopeHandle = RequestSnippetScope(ProjectHandle, PackageHandle, Path, SnippetHandle);
			const TQueryHandle<FSnippetGlitches> GlitchesHandle = QuerySession.RequestQuery(&SnippetGlitchesQuery, ProjectHandle, SnippetHandle, TLazyQueryHandle<FScope>(ScopeHandle));
			NumGlitches += GlitchesHandle.Get()->Glitches.Num();
			++NumSnippets;
		}

		for (const TQueryHandle<FDesugaredModule>& Submodule : Module->Submodules)
		{
			CountModuleGlitches(ProjectHandle, PackageHandle, uLang::CUTF8String("%s/%s", Path.AsCString(), Submodule.Get()->Name.AsCString()), Submodule, NumSnippets, NumGlitches);
		}
	}

	// One line per group of handle entries: by the type of their value, or by the query that makes them
	void PrintHandles(bool bByQuery) const
	{
		const double Megabyte = 1024.0 * 1024.0;

		UE_LOGF(LogVerseTestIncremental, Display, "  Handles by %ls:", bByQuery ? TEXT("the query that makes them") : TEXT("the type of their value"));
		UE_LOGF(LogVerseTestIncremental, Display, "     handles      empty  forwarded with value   contents  content MB  if not shared MB  bytes each");

		FHandleGroupStats Total;
		for (const FHandleGroupStats& Group : QuerySession.GetHandleStats(bByQuery))
		{
			UE_LOGF(LogVerseTestIncremental, Display, "  %10llu %10llu %10llu %10llu %10llu  %10.1f  %16.1f  %10.0f  %ls",
				Group.NumHandles, Group.NumEmpty, Group.NumForwarded, Group.NumWithValue, Group.NumContents,
				Group.ContentBytes / Megabyte, Group.ValueBytes / Megabyte,
				Group.NumContents != 0 ? static_cast<double>(Group.ContentBytes) / Group.NumContents : 0.0, *Group.Name);

			Total.NumHandles += Group.NumHandles;
			Total.NumEmpty += Group.NumEmpty;
			Total.NumForwarded += Group.NumForwarded;
			Total.NumWithValue += Group.NumWithValue;
			Total.NumPending += Group.NumPending;
			Total.ValueBytes += Group.ValueBytes;
		}
		UE_LOGF(LogVerseTestIncremental, Display, "  %10llu %10llu %10llu %10llu  in all, %llu not finalized, %.1f MB if no content were shared",
			Total.NumHandles, Total.NumEmpty, Total.NumForwarded, Total.NumWithValue, Total.NumPending, Total.ValueBytes / Megabyte);
	}

	// What the session holds, next to what the process uses
	void PrintMemory() const
	{
		const FQueryMemoryStats Stats = QuerySession.GetMemoryStats();
		const FPlatformMemoryStats Process = FPlatformMemory::GetStats();
		const double Megabyte = 1024.0 * 1024.0;

		UE_LOGF(LogVerseTestIncremental, Display, "  Memory: %.0f MB used by the process, %.0f MB at its peak", Process.UsedPhysical / Megabyte, Process.PeakUsedPhysical / Megabyte);
		UE_LOGF(LogVerseTestIncremental, Display, "    %8.0f MB  %llu contents", Stats.ContentBytes / Megabyte, Stats.NumContents);
		UE_LOGF(LogVerseTestIncremental, Display, "    %8.0f MB  %llu handle entries", Stats.HandleBytes / Megabyte, Stats.NumHandles);
		UE_LOGF(LogVerseTestIncremental, Display, "                   %llu of them metadata: %llu with a value, %llu forwarded", Stats.NumMetadataEntries, Stats.NumMetadataWithValue, Stats.NumMetadataForwarded);
		UE_LOGF(LogVerseTestIncremental, Display, "    %8.0f MB  %llu execution records, without their lists", Stats.RecordBytes / Megabyte, Stats.NumRecords);
		UE_LOGF(LogVerseTestIncremental, Display, "    %8.0f MB    their arguments", Stats.RecordArgumentBytes / Megabyte);
		UE_LOGF(LogVerseTestIncremental, Display, "    %8.0f MB    the handles they opened", Stats.RecordOpenedBytes / Megabyte);
		UE_LOGF(LogVerseTestIncremental, Display, "    %8.0f MB    the handles they made", Stats.RecordCreatedBytes / Megabyte);
		UE_LOGF(LogVerseTestIncremental, Display, "    not counted: %llu values loaded from their content", Stats.NumLiveObjects);
	}

	// Semantic analysis through the queries, of one package: what each snippet declares, the type of each data definition
	// and what its names resolve to, and the members of each module.
	// bCompare: with the relations between types, which only `semacompare` asks and which are then counted with the rest.
	// Then the digest of the package, which `semacompare` prints line by line next to Legacy's.
	void Sema(const FString& PackageName, bool bCompare = false)
	{
		if (ProjectFilePath.IsEmpty())
		{
			UE_LOGF(LogVerseTestIncremental, Display, "No project is open. Use `open <project>` first.");
			return;
		}

		SemaFacts.Reset();
		SemaIdentifiers.Reset();
		TypedDataDefinitions.Reset();
		BodyRingSignaturePlaces.Reset();
		RelatedData.Reset();
		RelatedFunctions.Reset();
		SemaRelations.Reset();
		SemaModulePaths.Reset();
		SemaPartsPaths.Reset();

		const FQueryCounters QueriesBefore = StartCountingQueries();
		const FFileSystemCounters FileSystemBefore = FileSystem->GetCounters();
		BeginQuerySession();
		const TQueryHandle<FDesugaredProject> ProjectHandle = QuerySession.RequestQuery(&DesugarProjectQuery, ProjectFilePath);

		TArray<TQueryHandle<FDesugaredPackage>> Packages;
		for (const TQueryHandle<FCompilationUnit>& Unit : ProjectHandle.Get()->CompilationUnits)
		{
			for (const FCompilationUnitPackage& UnitPackage : Unit.Get()->Packages)
			{
				Packages.Add(UnitPackage.Package);
			}
		}

		const uLang::CUTF8String Name = ToUtf8String(PackageName);
		const TQueryHandle<FDesugaredPackage>* Package = Packages.FindByPredicate([&Name](const TQueryHandle<FDesugaredPackage>& Candidate) { return Name == GetPackageName(Candidate); });
		if (Package == nullptr)
		{
			UE_LOGF(LogVerseTestIncremental, Display, "Usage: sema <package>, where package is one of:");
			for (const TQueryHandle<FDesugaredPackage>& Candidate : Packages)
			{
				UE_LOGF(LogVerseTestIncremental, Display, "  %s", GetPackageName(Candidate));
			}
			return;
		}

		PrintPackageGlitches(ProjectHandle, *Package);
		PrintModuleDeclarations(ProjectHandle, *Package, Package->Get()->Settings.Get()->Settings._VersePath, Package->Get()->RootModule);
		PrintBuiltInModules(ProjectHandle, *Package);
		if (bCompare)
		{
			AddTypeRelationFacts(ProjectHandle, Package->Get()->UploadedAtFNVersion, RelatedData);
			AddTypeRelationFacts(ProjectHandle, Package->Get()->UploadedAtFNVersion, RelatedFunctions);
			AddTypeJoinMeetFacts(ProjectHandle, Package->Get()->UploadedAtFNVersion, RelatedData);
			AddTypeJoinMeetFacts(ProjectHandle, Package->Get()->UploadedAtFNVersion, RelatedFunctions);
			AddTypeDistinctFacts(ProjectHandle, Package->Get()->UploadedAtFNVersion, RelatedData, false);
			AddTypeDistinctFacts(ProjectHandle, Package->Get()->UploadedAtFNVersion, RelatedFunctions, true);
		}

		const TQueryHandle<FPackageDigest> DigestHandle = QuerySession.RequestQuery(&PackageDigestQuery, ProjectHandle, *Package);
		SemaDigest = DigestHandle.Get()->Text;
		UE_LOGF(LogVerseTestIncremental, Display, "  %ls  digest of %ls, unfiltered", *LexToString(DigestHandle.GetContentHash()).Left(8), *PackageName);
		if (!bCompare)
		{
			PrintDigestText(SemaDigest);
		}
		PrintFileSystemCounters(FileSystem->GetCounters() - FileSystemBefore);
		PrintQueryCounters(QuerySession.GetQueryCounters() - QueriesBefore);
	}

	// The attributes of a built-in definition, in order, as the Legacy side of `semacompare` has them: "intrinsic, @available{4200}"
	static uLang::CUTF8String ListBuiltInAttributes(TConstArrayView<FBuiltInAttribute> Attributes)
	{
		uLang::CUTF8StringBuilder Text;
		for (const FBuiltInAttribute& Attribute : Attributes)
		{
			Text.Append(Text.IsFilled() ? ", " : "");
			Text.Append(Attribute.Type == VerseInc::SAttribute::EType::Attribute ? "@" : "");
			if (Attribute.Arguments.Num() == 0)
			{
				Text.Append(Attribute.Class.Get()->Name.ToStringView());
			}
			else
			{
				// The one archetype a built-in definition has is of `available`
				Text.AppendFormat("%s{%lld}", Attribute.Class.Get()->Name.AsCString(), static_cast<long long>(Attribute.Arguments[0].Value));
			}
		}
		return Text.MoveToString();
	}

	// The two facts of one built-in function, as the Legacy side of `semacompare` has them (ListBuiltInFacts)
	static void ListBuiltInFunctionFacts(const FBuiltInDefinition& Function, TArray<uLang::CUTF8String>& OutFacts)
	{
		const FFunctionType& FunctionType = *Function.Signature.FunctionType.Get();

		uLang::CUTF8StringBuilder Text;
		Text.Append("signature ");
		Text.Append(TypeText(Function.Signature.FunctionType));

		// AsCode leaves out the names of the parameters, the negative type of a reference and the type of a type variable
		const auto AsCodeWithReference = [](const TQueryHandle<FType>& Type)
		{
			const FReferenceType* Reference = GetNormalType(Type).Get()->As<FReferenceType>();
			return Reference == nullptr ? TypeText(Type)
				: uLang::CUTF8String("ref(%s, %s)", TypeText(Reference->NegativeValueType).AsCString(), TypeText(Reference->PositiveValueType).AsCString());
		};
		const char* Separator = "  params ";
		for (const TQueryHandle<FBuiltInDefinition>& ParamHandle : Function.Signature.Params)
		{
			const FBuiltInDefinition& Param = *ParamHandle.Get();
			Text.AppendFormat("%s%s:%s", Separator, Param.Name.AsCString(), AsCodeWithReference(Param.Type).AsCString());
			Separator = ", ";
		}
		if (GetNormalType(FunctionType.ReturnType).Get()->IsA<FReferenceType>())
		{
			Text.AppendFormat("  returns %s", AsCodeWithReference(FunctionType.ReturnType).AsCString());
		}
		Separator = "  where ";
		for (const TQueryHandle<FTypeVariableType>& VariableHandle : FunctionType.TypeVariables)
		{
			const FTypeVariableType& Variable = *VariableHandle.Get();
			Text.AppendFormat("%s%s:%s", Separator, Variable.Name.AsCString(), TypeText(Variable.PositiveType).AsCString());
			if (Variable.NegativeType != Variable.PositiveType)
			{
				Text.AppendFormat(" negative %s", TypeText(Variable.NegativeType).AsCString());
			}
			Separator = ", ";
		}
		Text.Append(FunctionType.bImplicitlySpecialized ? "  implicitly specialized" : "");

		Text.AppendFormat("  access %s", ToString(Function.DefinitionAccess));
		if (Function.Attributes.Num() > 0)
		{
			Text.AppendFormat("  attributes %s", ListBuiltInAttributes(Function.Attributes).AsCString());
		}
		if (Function.ExtensionFieldAccessorKind == EExtensionFieldAccessorKind::ExtensionMethod)
		{
			Text.Append("  extension method");
		}
		else if (Function.ExtensionFieldAccessorKind == EExtensionFieldAccessorKind::ExtensionDataMember)
		{
			Text.Append("  extension data member");
		}
		OutFacts.Add(Text.MoveToString());

		uLang::CUTF8StringBuilder Structure;
		Structure.Append("signature structure ");
		Structure.Append(DumpType(Function.Signature.FunctionType));
		for (const TQueryHandle<FBuiltInDefinition>& ParamHandle : Function.Signature.Params)
		{
			const FBuiltInDefinition& Param = *ParamHandle.Get();
			Structure.AppendFormat("  param %s:", Param.Name.AsCString());
			Structure.Append(DumpType(Param.Type));
		}
		OutFacts.Add(Structure.MoveToString());
	}

	// The scope of a snippet of the package's part of the module at Path
	TQueryHandle<FScope> RequestSnippetScope(const TQueryHandle<FDesugaredProject>& ProjectHandle, const TQueryHandle<FDesugaredPackage>& PackageHandle, const uLang::CUTF8String& Path, const TQueryHandle<FDesugaredSnippet>& SnippetHandle)
	{
		return QuerySession.RequestQuery(&ScopeQuery, MakeSnippetScopeKey(ProjectHandle, PackageHandle, Path, SnippetHandle));
	}

	// The lines of a built-in definition under its name, and the facts `semacompare` has the Legacy compiler's side of
	void PrintBuiltInMember(const FModuleMember& Member)
	{
		const FBuiltInDefinition& BuiltIn = *Member.BuiltIn.Get();
		// As the Legacy side of `semacompare` has it: "function x3"
		const uLang::CUTF8String KindAndCount = BuiltIn.NumDefinitions > 1 ? uLang::CUTF8String("%s x%d", ToString(BuiltIn.Kind), BuiltIn.NumDefinitions) : uLang::CUTF8String(ToString(BuiltIn.Kind));
		UE_LOGF(LogVerseTestIncremental, Display, "      %ls  member %s  built-in %s", *LexToString(Member.BuiltIn.GetContentHash()).Left(8), GetQualifiedName(BuiltIn).AsCString(), KindAndCount.AsCString());
		if (!BuiltIn.AliasType.IsNullOrEmpty())
		{
			const TQueryHandle<FType> TypeHandle = BuiltIn.AliasType;
			UE_LOGF(LogVerseTestIncremental, Display, "        %ls  type %s", *LexToString(TypeHandle.GetContentHash()).Left(8), TypeText(TypeHandle).AsCString());
		}

		// The facts `semacompare` has the Legacy compiler's side of
		FSemaFact Place;
		Place.Path = BuiltIn.ModulePath;
		const uLang::CUTF8String QualifiedName = GetQualifiedName(BuiltIn);
		AddSemaFact(Place, uLang::CUTF8String("built-in %s  %s", QualifiedName.AsCString(), KindAndCount.AsCString()));
		if (!BuiltIn.AliasType.IsNullOrEmpty())
		{
			AddSemaFact(Place, uLang::CUTF8String("built-in %s  type %s", QualifiedName.AsCString(), TypeText(BuiltIn.AliasType).AsCString()));
			AddSemaFact(Place, uLang::CUTF8String("built-in %s  type structure %s", QualifiedName.AsCString(), DumpType(BuiltIn.AliasType).AsCString()));
		}

		// What else the entry has, each line as the Legacy side writes it
		TArray<uLang::CUTF8String> Details;
		if (BuiltIn.Kind != EDefinitionKind::Function)
		{
			Details.Add(uLang::CUTF8String("access %s", ToString(BuiltIn.DefinitionAccess)));
		}
		if (BuiltIn.Attributes.Num() > 0)
		{
			Details.Add(uLang::CUTF8String("attributes %s", ListBuiltInAttributes(BuiltIn.Attributes).AsCString()));
		}
		if (!BuiltIn.Type.IsNullOrEmpty())
		{
			Details.Add(uLang::CUTF8String("type %s", TypeText(BuiltIn.Type).AsCString()));
			Details.Add(uLang::CUTF8String("type structure %s  negative %s", DumpType(BuiltIn.Type).AsCString(), DumpType(BuiltIn.NegativeType).AsCString()));
		}
		if (!BuiltIn.Super.IsNullOrEmpty())
		{
			Details.Add(uLang::CUTF8String("super %s", BuiltIn.Super.Get()->Name.AsCString()));
		}
		for (const TQueryHandle<FBuiltInDefinition>& DataMemberHandle : BuiltIn.Members)
		{
			const FBuiltInDefinition& DataMember = *DataMemberHandle.Get();
			Details.Add(uLang::CUTF8String("member %s:%s%s", DataMember.Name.AsCString(), TypeText(DataMember.Type).AsCString(), DataMember.bHasDefault ? "  has default" : ""));
			Details.Add(uLang::CUTF8String("member %s  type structure %s  negative %s", DataMember.Name.AsCString(), DumpType(DataMember.Type).AsCString(), DumpType(DataMember.NegativeType).AsCString()));
		}
		for (const TQueryHandle<FBuiltInDefinition>& FunctionHandle : BuiltIn.Functions)
		{
			ListBuiltInFunctionFacts(*FunctionHandle.Get(), Details);
		}
		for (const uLang::CUTF8String& Detail : Details)
		{
			UE_LOGF(LogVerseTestIncremental, Display, "        %s", Detail.AsCString());
			AddSemaFact(Place, uLang::CUTF8String("built-in %s  %s", QualifiedName.AsCString(), Detail.AsCString()));
		}
	}

	// The parts of a module, once for each module, in their order: the package of each, and of the part of a `module{..}`
	// definition where the macro is. As the Legacy side of `semacompare` has it (ListModulePartsFacts).
	void PrintModuleParts(const TQueryHandle<FModuleParts>& PartsHandle, const TQueryHandle<FDesugaredPackage>& PackageHandle, const char* Indent)
	{
		const FModuleParts& Parts = *PartsHandle.Get();
		if (SemaPartsPaths.Contains(Parts.Path))
		{
			return;
		}
		SemaPartsPaths.Add(Parts.Path);

		uLang::CUTF8StringBuilder Text;
		Text.Append("module parts: ");
		for (const FModulePart& Part : Parts.Parts)
		{
			if (&Part != &Parts.Parts[0])
			{
				Text.Append(", ");
			}

			// The built-in part is of the Legacy compiler's own package
			Text.Append(Part.Package.Identity.IsZero() ? "$BuiltIn" : GetPackageName(Part.Package));
			if (!Part.Definition.Identity.IsZero())
			{
				const VerseInc::CExprDefinition& Definition = static_cast<const VerseInc::CExprDefinition&>(*Part.Definition.Get()->Node.Get());
				if (const VerseLegacy::Verse::Vst::Node* VstNode = Definition.Value()->GetMappedVstNode().Get())
				{
					Text.AppendFormat(" module{}@%s:%d:%d", GetSnippetFileName(VstNode->GetSnippetPath()).AsCString(), VstNode->Whence().BeginRow() + 1, VstNode->Whence().BeginColumn() + 1);
				}
			}
		}

		FSemaFact Place;
		Place.Path = Parts.Path;
		UE_LOGF(LogVerseTestIncremental, Display, "%s%ls  %s", Indent, *LexToString(PartsHandle.GetContentHash()).Left(8), Text.AsCString());
		AddSemaFact(Place, Text.MoveToString());

		// Who can access the module, through the definition a lookup gives of it. Copied: a request can run queries.
		const TQueryHandle<FDesugaredProject> ProjectHandle = Parts.Project;
		const uLang::CUTF8String Path = Parts.Path;
		const VerseLegacy::EPackageRole Root = Parts.Root;
		const TQueryHandle<FDefinitionAccessLevel> AccessHandle = QuerySession.RequestQuery(&DefinitionAccessLevelQuery, ProjectHandle, QuerySession.RequestQuery(&ModuleDefinitionQuery, ProjectHandle, Root, Path));
		const uLang::CUTF8String AccessText = uLang::CUTF8String("module %s", GetAccessLevelText(*AccessHandle.Get()).AsCString());
		UE_LOGF(LogVerseTestIncremental, Display, "%s%ls  %s", Indent, *LexToString(AccessHandle.GetContentHash()).Left(8), AccessText.AsCString());
		AddSemaFact(Place, AccessText);

		PrintModuleMemberKinds(PartsHandle, PackageHandle, Place, Indent);
	}

	// "module members  class c, data X, function F, module M": the definitions of a module that are of the package, each by
	// its kind and name, as the Legacy side of `semacompare` has them (ListModuleMembersFact): sorted by name, then kind.
	// With the content hash of the module's members.
	void PrintModuleMemberKinds(const TQueryHandle<FModuleParts>& PartsHandle, const TQueryHandle<FDesugaredPackage>& PackageHandle, const FSemaFact& Place, const char* Indent)
	{
		// Copied: a request can run queries
		const TQueryHandle<FDesugaredProject> ProjectHandle = PartsHandle.Get()->Project;
		const uLang::CUTF8String Path = PartsHandle.Get()->Path;
		const VerseLegacy::EPackageRole Root = PartsHandle.Get()->Root;
		const TQueryHandle<FModuleMembers> MembersHandle = QuerySession.RequestQuery(&ModuleMembersQuery, PartsHandle);
		const TArray<FModuleMember> Members = MembersHandle.Get()->Members.ToArray();

		struct FMemberKind
		{
			uLang::CUTF8String Name;
			const char* Kind = nullptr;
		};
		TArray<FMemberKind> Kinds;
		bool bHandled = true;
		for (const FModuleMember& Member : Members)
		{
			// The module of the name is one definition, however many parts it has: of the package if it has a part of it
			if (Member.bSubmodule || Member.bModuleDefinition)
			{
				const TQueryHandle<FModuleParts> SubmoduleHandle = QuerySession.RequestQuery(&ModulePartsQuery, ProjectHandle, Root, GetSubmodulePath(Path, Member.Name));
				if (SubmoduleHandle.Get()->Parts.ContainsByPredicate([&PackageHandle](const FModulePart& Part) { return Part.Package == PackageHandle; }))
				{
					Kinds.Add({ Member.Name, ToString(EDefinitionKind::Module) });
				}
			}

			for (const TQueryHandle<FDefinition>& DeclarationHandle : Member.Declarations)
			{
				if (DeclarationHandle.Get()->Scope.Get()->Package != PackageHandle)
				{
					continue;
				}

				// Copied: a request can run queries
				const FDefinitionKindText Kind = *QuerySession.RequestQuery(&FSession::DefinitionKindTextQuery, DeclarationHandle).Get();
				if (!Kind.bHasKind)
				{
					bHandled = false;
				}
				else if (Kind.Kind != EDefinitionKind::Module)
				{
					Kinds.Add({ Member.Name, ToString(Kind.Kind) });
				}
			}
		}
		Kinds.StableSort([](const FMemberKind& A, const FMemberKind& B)
		{
			const int32 NameOrder = FCStringAnsi::Strcmp(A.Name.AsCString(), B.Name.AsCString());
			return NameOrder != 0 ? NameOrder < 0 : FCStringAnsi::Strcmp(A.Kind, B.Kind) < 0;
		});

		uLang::CUTF8StringBuilder Text;
		Text.Append(bHandled ? "module members" : "module members: not handled");
		for (int32 Index = 0; bHandled && Index < Kinds.Num(); ++Index)
		{
			Text.AppendFormat("%s%s %s", Index == 0 ? "  " : ", ", Kinds[Index].Kind, Kinds[Index].Name.AsCString());
		}
		UE_LOGF(LogVerseTestIncremental, Display, "%s%ls  %s", Indent, *LexToString(MembersHandle.GetContentHash()).Left(8), Text.AsCString());
		AddSemaFact(Place, Text.MoveToString());
	}

	// The package's snippets of the module at Path, then the members of the whole module, then the same for its submodules
	void PrintModuleDeclarations(const TQueryHandle<FDesugaredProject>& ProjectHandle, const TQueryHandle<FDesugaredPackage>& PackageHandle, const uLang::CUTF8String& Path, const TQueryHandle<FDesugaredModule>& ModuleHandle)
	{
		// Each name through its own query, as a lookup reads it. The names are copied: a request can run queries.
		TArray<uLang::CUTF8String> Names;
		const TQueryHandle<FModuleParts> PartsHandle = QuerySession.RequestQuery(&ModulePartsQuery, ProjectHandle, GetRootRole(*PackageHandle.Get()), Path);
		const bool bHasPart = PartsHandle.Get()->Parts.ContainsByPredicate([&PackageHandle, &ModuleHandle](const FModulePart& Part) { return Part.Package == PackageHandle && Part.Module == ModuleHandle; });
		if (!bHasPart)
		{
			// A directory that is an error (AnalyzeFileModule): nothing in it is analyzed
			UE_LOGF(LogVerseTestIncremental, Display, "  module %s: the directory of package %s gives it no part", Path.AsCString(), GetPackageName(PackageHandle));
			return;
		}

		const TQueryHandle<FModuleMembers> MembersHandle = QuerySession.RequestQuery(&ModuleMembersQuery, PartsHandle);
		UE_LOGF(LogVerseTestIncremental, Display, "  %ls  module %s, %d parts", *LexToString(MembersHandle.GetContentHash()).Left(8), Path.AsCString(), PartsHandle.Get()->Parts.Num());
		PrintModuleParts(PartsHandle, PackageHandle, "    ");
		for (const FModuleMember& Member : MembersHandle.Get()->Members)
		{
			Names.Add(Member.Name);
		}
		SemaModulePaths.Add(Path);

		const FDesugaredModule* Module = ModuleHandle.Get();
		for (const TQueryHandle<FDesugaredSnippet>& SnippetHandle : Module->Snippets)
		{
			PrintSnippetDeclarations(ProjectHandle, SnippetHandle, RequestSnippetScope(ProjectHandle, PackageHandle, Path, SnippetHandle));
		}

		for (const uLang::CUTF8String& Name : Names)
		{
			const TQueryHandle<FModuleMember> MemberHandle = QuerySession.RequestQuery(&ModuleMemberQuery, PartsHandle, Name);
			const FModuleMember& Member = *MemberHandle.Get();
			UE_LOGF(LogVerseTestIncremental, Display, "    %ls  name %s", *LexToString(MemberHandle.GetContentHash()).Left(8), Member.Name.AsCString());

			for (const TQueryHandle<FDefinition>& DeclarationHandle : Member.Declarations)
			{
				const FDefinition& Declaration = *DeclarationHandle.Get();
				UE_LOGF(LogVerseTestIncremental, Display, "      member %s  %s", GetQualifiedName(Declaration).AsCString(), ToString(Declaration.Kind));
			}
			if (Member.bSubmodule)
			{
				UE_LOGF(LogVerseTestIncremental, Display, "      member (%s:)%s  submodule", Path.AsCString(), Member.Name.AsCString());
			}
			if (!Member.BuiltIn.IsNullOrEmpty())
			{
				PrintBuiltInMember(Member);
			}
		}

		for (const TQueryHandle<FDesugaredModule>& Submodule : Module->Submodules)
		{
			PrintModuleDeclarations(ProjectHandle, PackageHandle, uLang::CUTF8String("%s/%s", Path.AsCString(), Submodule.Get()->Name.AsCString()), Submodule);
		}
	}

	// The built-in definitions of each module the package has a part of and no directory of: the part of a `module{..}`
	// definition. With those under a directory's names, they are of every module the package has a part of, as the Legacy
	// side lists them (ListBuiltInFacts).
	void PrintBuiltInModules(const TQueryHandle<FDesugaredProject>& ProjectHandle, const TQueryHandle<FDesugaredPackage>& PackageHandle)
	{
		const FBuiltInModule BuiltInModule = MakeBuiltInModule();
		for (const uLang::CUTF8String& Path : {BuiltInModule.Path, BuiltInModule.NativePath})
		{
			const TQueryHandle<FModuleParts> PartsHandle = QuerySession.RequestQuery(&ModulePartsQuery, ProjectHandle, VerseLegacy::EPackageRole::Source, Path);
			const bool bHasPart = PartsHandle.Get()->Parts.ContainsByPredicate([&PackageHandle](const FModulePart& Part) { return Part.Package == PackageHandle; });
			if (!bHasPart || SemaModulePaths.Contains(Path))
			{
				continue;
			}

			// The names are copied: a request can run queries
			TArray<uLang::CUTF8String> Names;
			const TQueryHandle<FModuleMembers> MembersHandle = QuerySession.RequestQuery(&ModuleMembersQuery, PartsHandle);
			UE_LOGF(LogVerseTestIncremental, Display, "  %ls  module %s, %d parts: its built-in definitions", *LexToString(MembersHandle.GetContentHash()).Left(8), Path.AsCString(), PartsHandle.Get()->Parts.Num());
			for (const FModuleMember& Member : MembersHandle.Get()->Members)
			{
				if (!Member.BuiltIn.IsNullOrEmpty())
				{
					Names.Add(Member.Name);
				}
			}
			for (const uLang::CUTF8String& Name : Names)
			{
				const TQueryHandle<FModuleMember> MemberHandle = QuerySession.RequestQuery(&ModuleMemberQuery, PartsHandle, Name);
				UE_LOGF(LogVerseTestIncremental, Display, "    %ls  name %s", *LexToString(MemberHandle.GetContentHash()).Left(8), Name.AsCString());
				PrintBuiltInMember(*MemberHandle.Get());
			}
		}
	}

	// The plain identifiers of a data definition that analysis looks up from its scope: its attributes and its type
	static void GetLookedUpNames(const VerseInc::CExpressionBase& Member, TArray<uLang::CUTF8String>& OutNames)
	{
		const auto AddIdentifier = [&OutNames](const VerseInc::CExpressionBase* Expression)
		{
			if (Expression != nullptr && Expression->GetNodeType() == VerseInc::EAstNodeType::Identifier_Unresolved)
			{
				const VerseInc::CExprIdentifierUnresolved& Identifier = static_cast<const VerseInc::CExprIdentifierUnresolved&>(*Expression);
				if (!Identifier.Context() && !Identifier.Qualifier())
				{
					OutNames.AddUnique(uLang::CUTF8String(Identifier._Symbol.GetText()));
				}
			}
		};
		const auto AddAttributes = [&AddIdentifier](const VerseInc::CExpressionBase* Expression)
		{
			if (Expression != nullptr)
			{
				for (const VerseInc::SAttribute& Attribute : Expression->_Attributes)
				{
					AddIdentifier(Attribute._Expression.Get());
				}
			}
		};

		if (Member.GetNodeType() != VerseInc::EAstNodeType::Definition)
		{
			return;
		}
		const VerseInc::CExprDefinition& Definition = static_cast<const VerseInc::CExprDefinition&>(Member);

		AddAttributes(&Definition);
		const VerseInc::CExpressionBase* Element = Definition.Element().Get();
		AddAttributes(Element);
		if (Element != nullptr && Element->GetNodeType() == VerseInc::EAstNodeType::Definition_Var)
		{
			AddAttributes(static_cast<const VerseInc::CExprVar&>(*Element).Operand().Get());
		}
		AddIdentifier(Definition.ValueDomain().Get());
	}

	// A data definition `sema` printed the type of
	struct FTypedDataDefinition
	{
		FSemaFact Place;
		uLang::CUTF8String QualifiedName;
		TQueryHandle<FType> PositiveType;
		TQueryHandle<FType> NegativeType;
	};
	TArray<FTypedDataDefinition> TypedDataDefinitions;

	// Where a parametric type is whose class or union is in a ring of such bodies (FTypeDependencies::BodiesOfRing)
	TArray<FSemaFact> BodyRingSignaturePlaces;

	// For each typed data definition, the first one in fact order whose type has the same handle
	void AddTypeIdentityFacts()
	{
		TypedDataDefinitions.StableSort([](const FTypedDataDefinition& A, const FTypedDataDefinition& B)
		{
			if (A.Place.Path != B.Place.Path)
			{
				return A.Place.Path < B.Place.Path;
			}
			if (A.Place.Row != B.Place.Row)
			{
				return A.Place.Row < B.Place.Row;
			}
			return A.Place.Column < B.Place.Column;
		});

		for (const FTypedDataDefinition& Typed : TypedDataDefinitions)
		{
			if (IsUnknownType(Typed.PositiveType) || IsUnknownType(Typed.NegativeType))
			{
				// TODO: a type made of the unknown type, which a definition before this one whose type is not handled may have too
				AddSemaFact(Typed.Place, "type identity: not handled");
				continue;
			}
			const FTypedDataDefinition* FirstPositive = TypedDataDefinitions.FindByPredicate([&Typed](const FTypedDataDefinition& Other) { return Other.PositiveType == Typed.PositiveType; });
			const FTypedDataDefinition* FirstNegative = TypedDataDefinitions.FindByPredicate([&Typed](const FTypedDataDefinition& Other) { return Other.NegativeType == Typed.NegativeType; });
			AddSemaFact(Typed.Place, uLang::CUTF8String("type identity %s  negative %s", FirstPositive->QualifiedName.AsCString(), FirstNegative->QualifiedName.AsCString()));
		}
	}

	// A data definition or function of a snippet or of the body of a `module{..}` that `sema` printed, with its type where a
	// query has it. No member of a class: the legacy side lists none.
	struct FRelatedDefinition
	{
		FSemaFact Place;
		uLang::CUTF8String QualifiedName;

		// Null where the type or the signature is not handled
		TQueryHandle<FType> PositiveType;
		TQueryHandle<FType> NegativeType;

		// A function that declares no return type: the legacy compiler's return types of it are flow types
		bool bFlowReturnType = false;

		// As BodyRingSignaturePlaces has its place
		bool bBodyRingSignature = false;
	};
	TArray<FRelatedDefinition> RelatedData;
	TArray<FRelatedDefinition> RelatedFunctions;

	// A relation the queries answered
	struct FQueriesRelationFact : FTypeRelationFact
	{
		// As FTypeRelationsText::bInstancePair, of the two types related
		bool bInstancePair = false;

		// The second of the two is the signature of a function of a ring of bodies (BodyRingSignaturePlaces), and where it is
		bool bBodyRingSignature = false;
		int32 NextRow = 0;
		int32 NextColumn = 0;
	};

	// The relations `semacompare` asked, which it tallies apart from the facts
	TArray<FQueriesRelationFact> SemaRelations;

	void AddRelationFact(const FRelatedDefinition& First, const FRelatedDefinition& Next, const char* Relation, const uLang::CUTF8String& Answer, bool bInstancePair)
	{
		FQueriesRelationFact& Fact = SemaRelations.AddDefaulted_GetRef();
		Fact.Path = First.Place.Path;
		Fact.Row = First.Place.Row;
		Fact.Column = First.Place.Column;
		Fact.Relation = uLang::CUTF8String("%s %s", Relation, Next.QualifiedName.AsCString());
		Fact.Answer = Answer;
		Fact.bInstancePair = bInstancePair;
		Fact.bSameButInstances = !First.PositiveType.IsNullOrEmpty() && !Next.PositiveType.IsNullOrEmpty() && IsSameButForInstances(DumpType(First.PositiveType), DumpType(Next.PositiveType));
		Fact.bBodyRingSignature = Next.bBodyRingSignature;
		Fact.NextRow = Next.Place.Row;
		Fact.NextColumn = Next.Place.Column;
	}

	// The relations of the type of each definition with that of the next one of its snippet, in the order they are written: one
	// fact per relation, at the first of the two, and one line for the pair, with the content hash of the query
	void AddTypeRelationFacts(const TQueryHandle<FDesugaredProject>& ProjectHandle, uint32 UploadedAtFNVersion, TArray<FRelatedDefinition>& Definitions)
	{
		Definitions.StableSort([](const FRelatedDefinition& A, const FRelatedDefinition& B)
		{
			if (A.Place.Path != B.Place.Path)
			{
				return A.Place.Path < B.Place.Path;
			}
			if (A.Place.Row != B.Place.Row)
			{
				return A.Place.Row < B.Place.Row;
			}
			return A.Place.Column < B.Place.Column;
		});

		for (int32 Index = 0; Index + 1 < Definitions.Num(); ++Index)
		{
			const FRelatedDefinition& First = Definitions[Index];
			const FRelatedDefinition& Next = Definitions[Index + 1];
			if (First.Place.Path != Next.Place.Path)
			{
				continue;
			}

			FTypeRelationsText Text;
			FString Hash(TEXT("--------"));
			if (First.PositiveType.IsNullOrEmpty() || Next.PositiveType.IsNullOrEmpty())
			{
				// The type or the signature of one of the two is not handled
				Text.Subtype = "not handled: type of a definition";
				Text.Supertype = Text.Subtype;
				Text.Equivalent = Text.Subtype;
				Text.Matches = Text.Subtype;
			}
			else
			{
				const TQueryHandle<FTypeRelationsText> TextHandle =
					QuerySession.RequestQuery(&FSession::TypeRelationsTextQuery, ProjectHandle, UploadedAtFNVersion, First.PositiveType, Next.PositiveType, Next.NegativeType);
				Hash = LexToString(TextHandle.GetContentHash()).Left(8);
				Text = *TextHandle.Get();
			}
			UE_LOGF(LogVerseTestIncremental, Display, "  %ls  relations %s %s: subtype %s, supertype %s, equivalent %s, matches %s%s", *Hash, First.QualifiedName.AsCString(),
				Next.QualifiedName.AsCString(), Text.Subtype.AsCString(), Text.Supertype.AsCString(), Text.Equivalent.AsCString(), Text.Matches.AsCString(),
				Text.bInstancePair ? ", instance pair" : "");

			AddRelationFact(First, Next, "subtype", Text.Subtype, Text.bInstancePair);
			AddRelationFact(First, Next, "supertype", Text.Supertype, Text.bInstancePair);
			AddRelationFact(First, Next, "equivalent", Text.Equivalent, Text.bInstancePair);
			AddRelationFact(First, Next, "matches", Text.Matches, Text.bInstancePair);
		}
	}

	// The join of the positive type and the meet of the negative type of each definition with that of the next one of its
	// snippet, as AddTypeRelationFacts has the relations, which has sorted Definitions
	void AddTypeJoinMeetFacts(const TQueryHandle<FDesugaredProject>& ProjectHandle, uint32 UploadedAtFNVersion, const TArray<FRelatedDefinition>& Definitions)
	{
		for (int32 Index = 0; Index + 1 < Definitions.Num(); ++Index)
		{
			const FRelatedDefinition& First = Definitions[Index];
			const FRelatedDefinition& Next = Definitions[Index + 1];
			if (First.Place.Path != Next.Place.Path)
			{
				continue;
			}

			FTypeJoinMeetText Text;
			FString Hash(TEXT("--------"));
			if (First.PositiveType.IsNullOrEmpty() || Next.PositiveType.IsNullOrEmpty())
			{
				// The type or the signature of one of the two is not handled
				Text.Join = "not handled: type of a definition";
				Text.Meet = Text.Join;
			}
			else if (First.bFlowReturnType || Next.bFlowReturnType)
			{
				// TODO: the legacy compiler merges the other type into the flow type (MergeChild, LegacySemanticTypes.cpp:4185-4207),
				// which is not the join or meet of its child, all a type handle has: flow types
				Text.Join = "not handled: return type that is a flow type";
				Text.Meet = Text.Join;
			}
			else
			{
				const TQueryHandle<FTypeJoinMeetText> TextHandle = QuerySession.RequestQuery(&FSession::TypeJoinMeetTextQuery, ProjectHandle, UploadedAtFNVersion, First.PositiveType,
					Next.PositiveType, First.NegativeType, Next.NegativeType);
				Hash = LexToString(TextHandle.GetContentHash()).Left(8);
				Text = *TextHandle.Get();
			}
			UE_LOGF(LogVerseTestIncremental, Display, "  %ls  join %s %s: %s, meet %s%s", *Hash, First.QualifiedName.AsCString(), Next.QualifiedName.AsCString(),
				Text.Join.AsCString(), Text.Meet.AsCString(), Text.bInstancePair ? ", instance pair" : "");

			AddRelationFact(First, Next, "join", Text.Join, Text.bInstancePair);
			AddRelationFact(First, Next, "meet", Text.Meet, Text.bInstancePair);
		}
	}

	// Whether the type of each definition and that of the next one of its snippet share no value: `distinct` of the types of
	// two data definitions, `params distinct` of the parameter types of two functions. Definitions are in the order
	// AddTypeRelationFacts left them.
	void AddTypeDistinctFacts(const TQueryHandle<FDesugaredProject>& ProjectHandle, uint32 UploadedAtFNVersion, const TArray<FRelatedDefinition>& Definitions, bool bFunctions)
	{
		const char* Relation = bFunctions ? "params distinct" : "distinct";
		for (int32 Index = 0; Index + 1 < Definitions.Num(); ++Index)
		{
			const FRelatedDefinition& First = Definitions[Index];
			const FRelatedDefinition& Next = Definitions[Index + 1];
			if (First.Place.Path != Next.Place.Path)
			{
				continue;
			}

			uLang::CUTF8String Answer("not handled: type of a definition");
			FString Hash(TEXT("--------"));
			if (!First.PositiveType.IsNullOrEmpty() && !Next.PositiveType.IsNullOrEmpty())
			{
				TQueryHandle<FType> Type1 = First.PositiveType;
				TQueryHandle<FType> Type2 = Next.PositiveType;
				if (bFunctions)
				{
					Type1 = Type1.Get()->As<FFunctionType>()->ParamsType;
					Type2 = Type2.Get()->As<FFunctionType>()->ParamsType;
				}
				const TQueryHandle<FTypeText> TextHandle = QuerySession.RequestQuery(&FSession::TypeDistinctTextQuery, ProjectHandle, UploadedAtFNVersion, Type1, Type2);
				Hash = LexToString(TextHandle.GetContentHash()).Left(8);
				Answer = TextHandle.Get()->Text;
			}
			UE_LOGF(LogVerseTestIncremental, Display, "  %ls  %s %s %s: %s", *Hash, Relation, First.QualifiedName.AsCString(), Next.QualifiedName.AsCString(), Answer.AsCString());

			AddRelationFact(First, Next, Relation, Answer, false);
		}
	}

	void AddSemaFact(const FSemaFact& Place, const uLang::CUTF8String& Text)
	{
		FSemaFact& Fact = SemaFacts.Add_GetRef(Place);
		Fact.Text = Text;
	}

	static bool IsFactBefore(const FSemaFact& A, const FSemaFact& B)
	{
		if (A.Path != B.Path)
		{
			return A.Path < B.Path;
		}
		if (A.Row != B.Row)
		{
			return A.Row < B.Row;
		}
		if (A.Column != B.Column)
		{
			return A.Column < B.Column;
		}
		return A.Text < B.Text;
	}

	// A line of the identifier dump, of either side
	struct FPlacedIdentifier
	{
		uLang::CUTF8String Path;
		FIdentifierLine Line;
	};

	// Where a glitch of the legacy side is, 1-based as a line is. The end is after its last character.
	struct FGlitchPlace
	{
		uLang::CUTF8String Path;
		int32 Row = 0;
		int32 Column = 0;
		int32 EndRow = 0;
		int32 EndColumn = 0;
	};

	// How the identifier lines of the two sides compare, or the relations between types
	struct FIdentifierTotals
	{
		int32 NumSame = 0;
		int32 NumDifferent = 0;
		int32 NumLegacyOnly = 0;
		int32 NumQueriesOnly = 0;

		// Of the same relations, those that are the same once each flow type of the legacy side is its child
		int32 NumSameButFlowType = 0;

		// Of the same expression lines, those where the legacy side has an instantiated type, printed as the type it stands for
		int32 NumSameButInstantiatedType = 0;

		using FReasons = TArray<TPair<uLang::CUTF8String, int32>>;

		// The lines the queries do not handle, by reason
		int32 NumNotHandled = 0;
		FReasons NotHandled;

		// The lines where the queries have another answer than the legacy compiler by a rule they do not share, by reason
		int32 NumExpected = 0;
		FReasons Expected;

		// The lines where the queries have no answer and the legacy compiler has one, of the forms known to be so, by form
		int32 NumKnownDifferent = 0;
		FReasons KnownDifferent;

		static void AddReason(FReasons& Reasons, const uLang::CUTF8String& Reason)
		{
			TPair<uLang::CUTF8String, int32>* Count = Reasons.FindByPredicate([&Reason](const TPair<uLang::CUTF8String, int32>& Other) { return Other.Key == Reason; });
			if (Count == nullptr)
			{
				Count = &Reasons.Emplace_GetRef(Reason, 0);
			}
			++Count->Value;
		}

		void AddNotHandled(const uLang::CUTF8String& Reason)
		{
			++NumNotHandled;
			AddReason(NotHandled, Reason);
		}

		void AddExpected(const uLang::CUTF8String& Reason)
		{
			++NumExpected;
			AddReason(Expected, Reason);
		}

		void AddKnownDifference(const uLang::CUTF8String& Form)
		{
			++NumKnownDifferent;
			AddReason(KnownDifferent, Form);
		}

		// " (qualifier 1, super type 2)", empty of no reason
		static void AppendReasons(uLang::CUTF8StringBuilder& Text, FReasons Reasons)
		{
			Reasons.Sort([](const TPair<uLang::CUTF8String, int32>& A, const TPair<uLang::CUTF8String, int32>& B) { return A.Key < B.Key; });
			const char* Separator = " (";
			for (const TPair<uLang::CUTF8String, int32>& Reason : Reasons)
			{
				Text.AppendFormat("%s%s %d", Separator, Reason.Key.AsCString(), Reason.Value);
				Separator = ", ";
			}
			Text.Append(Reasons.IsEmpty() ? "" : ")");
		}

		// "12 same, 0 different, 3 not handled (qualifier 1, super type 2), 0 legacy only, 0 queries only", with bExpected
		// ", 2 expected (flags of an instance's argument 2)", of the relations ", 1 same but for a flow type of Legacy", and of
		// the expressions ", 1 same but for an instantiated type of Legacy". Where there is one, ", 1 known difference (function
		// of an overloaded name in type position 1)" after the queries only.
		uLang::CUTF8String ToText(bool bExpected, bool bRelations = false, bool bExpressions = false) const
		{
			uLang::CUTF8StringBuilder Text;
			Text.AppendFormat("%d same, %d different, %d not handled", NumSame, NumDifferent, NumNotHandled);
			AppendReasons(Text, NotHandled);
			Text.AppendFormat(", %d legacy only, %d queries only", NumLegacyOnly, NumQueriesOnly);
			if (NumKnownDifferent > 0)
			{
				Text.AppendFormat(", %d known difference", NumKnownDifferent);
				AppendReasons(Text, KnownDifferent);
			}
			if (bExpected)
			{
				Text.AppendFormat(", %d expected", NumExpected);
				AppendReasons(Text, Expected);
			}
			if (bRelations)
			{
				Text.AppendFormat(", %d same but for a flow type of Legacy", NumSameButFlowType);
			}
			if (bExpressions)
			{
				Text.AppendFormat(", %d same but for an instantiated type of Legacy", NumSameButInstantiatedType);
			}
			return Text.MoveToString();
		}
	};

	// Text, of the legacy side, with each "Flow(positive, T, castable, concrete)" replaced by its T: the queries have no
	// flow type, and a type that the legacy compiler has one for is its child
	static uLang::CUTF8String RemoveFlowTypes(const uLang::CUTF8String& Text)
	{
		FString Result(UTF8_TO_TCHAR(Text.AsCString()));
		for (;;)
		{
			// The last one has no other in it
			const int32 Positive = Result.Find(TEXT("Flow(positive, "), ESearchCase::CaseSensitive, ESearchDir::FromEnd);
			const int32 Negative = Result.Find(TEXT("Flow(negative, "), ESearchCase::CaseSensitive, ESearchDir::FromEnd);
			const int32 Start = FMath::Max(Positive, Negative);
			if (Start == INDEX_NONE)
			{
				break;
			}

			const int32 ChildStart = Start + FCString::Strlen(TEXT("Flow(positive, "));
			int32 End = ChildStart;
			for (int32 Depth = 0; End < Result.Len() && (Result[End] != TEXT(')') || Depth > 0); ++End)
			{
				Depth += Result[End] == TEXT('(') ? 1 : Result[End] == TEXT(')') ? -1 : 0;
			}

			FString Child = Result.Mid(ChildStart, End - ChildStart);
			Child.RemoveFromEnd(TEXT(", concrete"), ESearchCase::CaseSensitive);
			Child.RemoveFromEnd(TEXT(", castable"), ESearchCase::CaseSensitive);
			Result = Result.Left(Start) + Child + Result.Mid(End + 1);
		}
		return ToUtf8String(Result);
	}

	// Whether the two sides differ by type aliases in a weak map alone. The legacy compiler links the flow types of the key
	// and the value of a module `var` of weak map type, and what is used with the `var` later is joined into them: a key or
	// a value written with an alias of a class is the class once another type has flowed in. The queries have no flow type
	// and keep the alias: inside the weak map, and where the dump says the type of the expression comes from a use of such
	// a `var` (FIdentifierLine::WeakMapTypes), of the aliases its weak map names.
	static bool IsSameButForWeakMapAlias(const FIdentifierLine& QueriesLine, const uLang::CUTF8String& LegacyText)
	{
		TArray<FString> Aliases;
		for (const uLang::CUTF8String& Type : QueriesLine.WeakMapTypes)
		{
			AddWeakMapAliases(Type, Aliases);
		}
		return QueriesLine.NotHandled == EIdentifierNotHandled::None && !QueriesLine.bRejected && IsSameButForWeakMapAliases(LegacyText, QueriesLine.Resolution, Aliases);
	}

	// Where the first " [..]" of Text from From to before To is, the arguments of an instance of a parametric type
	static bool FindInstanceArguments(const FString& Text, int32 From, int32 To, int32& OutStart, int32& OutEnd)
	{
		OutStart = Text.Find(TEXT(" ["), ESearchCase::CaseSensitive, ESearchDir::FromStart, From);
		if (OutStart == INDEX_NONE || OutStart >= To)
		{
			return false;
		}
		OutEnd = OutStart + 1;
		for (int32 Depth = 0; OutEnd < To; ++OutEnd)
		{
			Depth += Text[OutEnd] == TEXT('[') ? 1 : Text[OutEnd] == TEXT(']') ? -1 : 0;
			if (Depth == 0)
			{
				++OutEnd;
				return true;
			}
		}
		return false;
	}

	// Text, of the query side, with the arguments of each instance of a parametric type taken out of the parameter type of
	// each variant of an instance of a union: each " [..]" of <parameter> in "CExprUnionLiteral type Function(<parameter>,
	// <union>, ..". False where it takes none out, or one that is not the arguments of <union> as the text has them: those
	// of a payload that is no instance over the type parameters of the union.
	static bool RemoveVariantParameterArguments(const FOffsetString& Text, FOffsetString& OutText)
	{
		static const TCHAR Variant[] = TEXT("CExprUnionLiteral type Function(");
		const int32 VariantLen = FCString::Strlen(Variant);
		const auto FindItemEnd = [](const FString& Text, int32 Start)
		{
			int32 End = Start;
			for (int32 Depth = 0; End < Text.Len() && ((Text[End] != TEXT(',') && Text[End] != TEXT(')')) || Depth > 0); ++End)
			{
				const TCHAR Char = Text[End];
				Depth += (Char == TEXT('(') || Char == TEXT('[') || Char == TEXT('{')) ? 1 : (Char == TEXT(')') || Char == TEXT(']') || Char == TEXT('}')) ? -1 : 0;
			}
			return End;
		};

		FString Result(UTF8_TO_TCHAR(Text.AsCString()));
		bool bRemoved = false;
		for (int32 Start = Result.Find(Variant, ESearchCase::CaseSensitive); Start != INDEX_NONE; Start = Result.Find(Variant, ESearchCase::CaseSensitive, ESearchDir::FromStart, Start + VariantLen))
		{
			const int32 ParameterStart = Start + VariantLen;
			int32 ParameterEnd = FindItemEnd(Result, ParameterStart);
			const int32 UnionStart = ParameterEnd + 2;
			int32 UnionArgumentsStart = INDEX_NONE;
			int32 UnionArgumentsEnd = INDEX_NONE;
			if (UnionStart >= Result.Len() || !FindInstanceArguments(Result, UnionStart, FindItemEnd(Result, UnionStart), UnionArgumentsStart, UnionArgumentsEnd))
			{
				continue;
			}
			const FString UnionArguments = Result.Mid(UnionArgumentsStart, UnionArgumentsEnd - UnionArgumentsStart);

			int32 ArgumentsStart = INDEX_NONE;
			int32 ArgumentsEnd = INDEX_NONE;
			while (FindInstanceArguments(Result, ParameterStart, ParameterEnd, ArgumentsStart, ArgumentsEnd))
			{
				if (Result.Mid(ArgumentsStart, ArgumentsEnd - ArgumentsStart) != UnionArguments)
				{
					return false;
				}
				Result.RemoveAt(ArgumentsStart, ArgumentsEnd - ArgumentsStart);
				ParameterEnd -= ArgumentsEnd - ArgumentsStart;
				bRemoved = true;
			}
		}
		OutText = uLang::CUTF8String(TCHAR_TO_UTF8(*Result));
		return bRemoved;
	}

	// Whether the two sides differ only in the arguments of the instances in the parameter type of a variant of an instance
	// of a parametric union. The legacy compiler substitutes the arguments of the instance in the type of the function that
	// makes the variant, where the payload is a parameter: a payload that is itself an instance of a parametric type stays
	// with no arguments. The queries substitute them in the payload: of an instance over the type parameters of the union
	// they are the arguments of the union's instance, and the legacy compiler's text is the queries' without them.
	static bool IsSameButForInstancePayload(const FIdentifierLine& QueriesLine, const uLang::CUTF8String& LegacyText)
	{
		FIdentifierLine Line = QueriesLine;
		return QueriesLine.bInstanceVariant && RemoveVariantParameterArguments(QueriesLine.Resolution, Line.Resolution) && IsSameResolution(Line, LegacyText);
	}

	static bool IsIdentifierChar(TCHAR Char)
	{
		return FChar::IsAlnum(Char) || Char == TEXT('_');
	}

	// Whether the two sides differ only where the legacy compiler has `any` and the queries have what a type variable of a
	// method is instantiated with, of a line the dump says has the type of a call of such a method (bInstanceOfMethodClass)
	static bool IsSameButForMethodVariables(const FIdentifierLine& QueriesLine, const uLang::CUTF8String& LegacyText)
	{
		return QueriesLine.bInstanceOfMethodClass && QueriesLine.NotHandled == EIdentifierNotHandled::None
			&& IsSameButForTypes(FString(UTF8_TO_TCHAR(LegacyText.AsCString())), FString(UTF8_TO_TCHAR(QueriesLine.Resolution.AsCString())),
				[&QueriesLine](const FString& LegacyType, const FString& QueriesType, int32)
			{
				return LegacyType == TEXT("Any") && QueriesLine.MethodVariableTypes.Contains(ToUtf8String(QueriesType));
			});
	}

	// Whether the two sides differ only where the queries have `any` or `false`, a bound of a type variable nothing has
	// flowed into, and the legacy compiler has a type the callee's type parameters are given, of an expression line the dump
	// says is of the call that is the body of a function with no return type and no parameter (InstanceBodyTypes), and
	// that the legacy compiler says has an instantiated type
	static bool IsSameButForInstanceBody(const FIdentifierLine& QueriesLine, const FIdentifierLine& LegacyLine)
	{
		return !QueriesLine.InstanceBodyTypes.IsEmpty() && LegacyLine.bInstantiatedType && QueriesLine.Kind == EIdentifierLineKind::Expression
			&& QueriesLine.NotHandled == EIdentifierNotHandled::None
			&& IsSameButForTypes(FString(UTF8_TO_TCHAR(LegacyLine.Resolution.AsCString())), FString(UTF8_TO_TCHAR(QueriesLine.Resolution.AsCString())),
				[&QueriesLine](const FString& LegacyType, const FString& QueriesType, int32)
			{
				return (QueriesType == TEXT("Any") || QueriesType == TEXT("False")) && QueriesLine.InstanceBodyTypes.Contains(ToUtf8String(LegacyType));
			});
	}

	// Whether the two sides differ only where the queries have `any` or `false`, a bound of a type variable nothing has
	// flowed into, of an expression line the dump says is of the archetype of a call that is the body of a constructor
	// function with no return type (bConstructedInstanceBody), and that the legacy compiler says has an instantiated type
	static bool IsSameButForConstructedInstance(const FIdentifierLine& QueriesLine, const FIdentifierLine& LegacyLine)
	{
		return QueriesLine.bConstructedInstanceBody && LegacyLine.bInstantiatedType && QueriesLine.Kind == EIdentifierLineKind::Expression
			&& QueriesLine.NotHandled == EIdentifierNotHandled::None
			&& IsSameButForTypes(FString(UTF8_TO_TCHAR(LegacyLine.Resolution.AsCString())), FString(UTF8_TO_TCHAR(QueriesLine.Resolution.AsCString())),
				[](const FString&, const FString& QueriesType, int32)
			{
				return QueriesType == TEXT("Any") || QueriesType == TEXT("False");
			});
	}

	// Whether the two sides differ only where the queries have the type of a binding of a pattern of `case` with no
	// annotation, of an expression line the dump says has a type from such a binding (bUntypedBinding). The legacy compiler
	// has the unknown type there, or `false` where it made a type of the unknown type; and where the result of the arm is
	// joined with those of the other arms it has their join alone, where the queries have the binding's type with no alias.
	static bool IsSameButForUntypedBinding(const FIdentifierLine& QueriesLine, const uLang::CUTF8String& LegacyText)
	{
		return QueriesLine.bUntypedBinding && QueriesLine.Kind == EIdentifierLineKind::Expression && QueriesLine.NotHandled == EIdentifierNotHandled::None
			&& IsSameButForTypes(FString(UTF8_TO_TCHAR(LegacyText.AsCString())), FString(UTF8_TO_TCHAR(QueriesLine.Resolution.AsCString())),
				[&QueriesLine](const FString& LegacyType, const FString& QueriesType, int32)
			{
				if (LegacyType == TEXT("Unknown") || LegacyType == TEXT("False"))
				{
					return QueriesLine.UntypedBindingTypes.Contains(ToUtf8String(QueriesType));
				}
				int32 Former = INDEX_NONE;
				return QueriesType.FindChar(TEXT('('), Former) && LegacyType.StartsWith(QueriesType.Left(Former + 1), ESearchCase::CaseSensitive)
					&& QueriesLine.UntypedBindingTypes.ContainsByPredicate([&QueriesType](const uLang::CUTF8String& Type) { return RemoveAliases(FString(UTF8_TO_TCHAR(Type.AsCString()))) == QueriesType; });
			});
	}

	// Text, of the legacy side, with each "type(T, T)" replaced by its T: of a type of types whose two types are two flow
	// types with the same child, the legacy compiler prints both
	static uLang::CUTF8String CollapseEqualTypeTypes(const uLang::CUTF8String& Text)
	{
		static const TCHAR TypeCall[] = TEXT("type(");
		const int32 TypeCallLen = FCString::Strlen(TypeCall);
		FString Result(UTF8_TO_TCHAR(Text.AsCString()));

		// From the last one: it has no other in it
		for (int32 Start = Result.Len() - TypeCallLen; Start >= 0; --Start)
		{
			if (FCString::Strncmp(&Result[Start], TypeCall, TypeCallLen) != 0 || (Start > 0 && IsIdentifierChar(Result[Start - 1])))
			{
				continue;
			}
			const int32 ChildStart = Start + TypeCallLen;
			int32 Comma = INDEX_NONE;
			int32 NumCommas = 0;
			int32 End = ChildStart;
			for (int32 Depth = 0; End < Result.Len() && (Result[End] != TEXT(')') || Depth > 0); ++End)
			{
				const TCHAR Char = Result[End];
				Depth += (Char == TEXT('(') || Char == TEXT('[') || Char == TEXT('{')) ? 1 : (Char == TEXT(')') || Char == TEXT(']') || Char == TEXT('}')) ? -1 : 0;
				if (Depth == 0 && Char == TEXT(',') && End + 1 < Result.Len() && Result[End + 1] == TEXT(' '))
				{
					Comma = End;
					++NumCommas;
				}
			}
			if (NumCommas != 1 || End >= Result.Len())
			{
				continue;
			}
			const FString First = Result.Mid(ChildStart, Comma - ChildStart);
			const FString Second = Result.Mid(Comma + 2, End - Comma - 2);
			if (First.Equals(Second, ESearchCase::CaseSensitive))
			{
				Result = Result.Left(Start) + First + Result.Mid(End + 1);
			}
		}
		return ToUtf8String(Result);
	}

	static bool IsIdentifierBefore(const FPlacedIdentifier& A, const FPlacedIdentifier& B)
	{
		if (A.Path != B.Path)
		{
			return A.Path < B.Path;
		}
		if (A.Line.Row != B.Line.Row)
		{
			return A.Line.Row < B.Line.Row;
		}
		if (A.Line.Column != B.Line.Column)
		{
			return A.Line.Column < B.Line.Column;
		}
		if (A.Line.Kind != B.Line.Kind)
		{
			return A.Line.Kind < B.Line.Kind;
		}
		return A.Line.Text < B.Line.Text;
	}

	// The lines of the identifier dump of the two sides joined by where they are, their kind and their text, each given to Print
	// with what it is: `same`, `different`, `not handled`, `legacy only` or `queries only`, and with what it resolves to on each
	// side, empty of a side with no line. Identifiers: the tally of the identifier lines. Expressions: that of the expression lines.
	// The file, the row and the column of "data (/p:)X@File.verse:3:1". False of a resolution with no place.
	static bool ReadDefinitionPlace(const uLang::CUTF8String& Resolution, uLang::CUTF8String& OutFile, int32& OutRow, int32& OutColumn)
	{
		const char* At = FCStringAnsi::Strrchr(Resolution.AsCString(), '@');
		const char* ColumnColon = At != nullptr ? FCStringAnsi::Strrchr(At, ':') : nullptr;
		if (ColumnColon == nullptr)
		{
			return false;
		}
		const char* RowColon = ColumnColon - 1;
		while (RowColon > At && *RowColon != ':')
		{
			--RowColon;
		}
		if (RowColon == At)
		{
			return false;
		}
		OutFile = uLang::CUTF8String(uLang::CUTF8StringView(At + 1, static_cast<size_t>(RowColon - At - 1)));
		OutRow = FCStringAnsi::Atoi(RowColon + 1);
		OutColumn = FCStringAnsi::Atoi(ColumnColon + 1);
		return OutRow > 0 && OutColumn > 0;
	}

	// LegacyGlitches: where the legacy side reports its glitches. An identifier the queries make an error of and the legacy
	// compiler resolves to the same definition is `expected` where a glitch of the legacy side is at it, or at another use
	// of the definition: which use of a definition it cannot use the legacy compiler makes an error of is by its order of
	// work. So is one of data where a glitch of the legacy side begins from the name of the data up to the use: data whose
	// declaration is reported has no type, and neither side reports its use as a type.
	static void CompareIdentifiers(TArray<FPlacedIdentifier>& Legacy, TArray<FPlacedIdentifier>& Queries, const TArray<FGlitchPlace>& LegacyGlitches, FIdentifierTotals& Identifiers, FIdentifierTotals& Expressions,
		TFunctionRef<void(const char* Outcome, const FPlacedIdentifier& Identifier, const uLang::CUTF8String& LegacyResolution, const uLang::CUTF8String& QueriesResolution)> Print)
	{
		const auto GetTotals = [&Identifiers, &Expressions](const FIdentifierLine& Line) -> FIdentifierTotals&
		{
			return Line.Kind == EIdentifierLineKind::Expression ? Expressions : Identifiers;
		};

		Legacy.StableSort(&IsIdentifierBefore);
		Queries.StableSort(&IsIdentifierBefore);

		// The definitions with a use, as either side resolves it, that a glitch of the legacy side is at
		const auto IsAtGlitch = [&LegacyGlitches](const FPlacedIdentifier& Placed)
		{
			return LegacyGlitches.ContainsByPredicate([&Placed](const FGlitchPlace& Glitch)
			{
				const FIdentifierLine& Line = Placed.Line;
				return Glitch.Path == Placed.Path && (Line.Row > Glitch.Row || (Line.Row == Glitch.Row && Line.Column >= Glitch.Column))
					&& (Line.Row < Glitch.EndRow || (Line.Row == Glitch.EndRow && (Line.Column < Glitch.EndColumn || Line.Column == Glitch.Column)));
			});
		};
		const auto IsDataReportedBefore = [&LegacyGlitches](const FPlacedIdentifier& Placed, const uLang::CUTF8String& LegacyResolution)
		{
			uLang::CUTF8String File;
			int32 Row = 0;
			int32 Column = 0;
			if (FCStringAnsi::Strncmp(LegacyResolution.AsCString(), "data ", 5) != 0 || !ReadDefinitionPlace(LegacyResolution, File, Row, Column)
				|| !FString(UTF8_TO_TCHAR(Placed.Path.AsCString())).EndsWith(FString(UTF8_TO_TCHAR(File.AsCString())), ESearchCase::CaseSensitive))
			{
				return false;
			}
			const auto IsBefore = [](int32 RowA, int32 ColumnA, int32 RowB, int32 ColumnB) { return RowA < RowB || (RowA == RowB && ColumnA < ColumnB); };
			return LegacyGlitches.ContainsByPredicate([&](const FGlitchPlace& Glitch)
			{
				return Glitch.Path == Placed.Path && !IsBefore(Glitch.Row, Glitch.Column, Row, Column) && IsBefore(Glitch.Row, Glitch.Column, Placed.Line.Row, Placed.Line.Column);
			});
		};
		TArray<uLang::CUTF8String> ReportedDefinitions;
		for (const FPlacedIdentifier& Placed : Queries)
		{
			const FIdentifierLine& Line = Placed.Line;
			if (Line.Kind == EIdentifierLineKind::Identifier && Line.NotHandled == EIdentifierNotHandled::None && !Line.bNotAccessible && !Line.bBeforeLocal && Line.Resolution.IsFilled() && IsAtGlitch(Placed))
			{
				ReportedDefinitions.AddUnique(uLang::CUTF8String(SkipDefinitionKind(Line.Resolution.AsCString())));
			}
		}
		for (const FPlacedIdentifier& Placed : Legacy)
		{
			const FIdentifierLine& Line = Placed.Line;
			if (Line.Kind == EIdentifierLineKind::Identifier && Line.Resolution != "error" && Line.Resolution != "unresolved" && IsAtGlitch(Placed))
			{
				ReportedDefinitions.AddUnique(uLang::CUTF8String(SkipDefinitionKind(Line.Resolution.AsCString())));
			}
		}

		int32 LegacyIndex = 0;
		int32 QueriesIndex = 0;
		while (LegacyIndex < Legacy.Num() || QueriesIndex < Queries.Num())
		{
			const bool bHasLegacy = LegacyIndex < Legacy.Num();
			const bool bHasQueries = QueriesIndex < Queries.Num();
			if (bHasLegacy && (!bHasQueries || IsIdentifierBefore(Legacy[LegacyIndex], Queries[QueriesIndex])))
			{
				const FIdentifierLine& LegacyLine = Legacy[LegacyIndex].Line;
				if (LegacyLine.bMayBeNoUse)
				{
					// A line the query side may not have, where its analysis kept no node: not handled
					GetTotals(LegacyLine).AddNotHandled("value domain");
					Print("not handled", Legacy[LegacyIndex], LegacyLine.Resolution, uLang::CUTF8String());
				}
				else
				{
					++GetTotals(LegacyLine).NumLegacyOnly;
					Print("legacy only", Legacy[LegacyIndex], LegacyLine.Resolution, uLang::CUTF8String());
				}
				++LegacyIndex;
				continue;
			}
			if (bHasQueries && (!bHasLegacy || IsIdentifierBefore(Queries[QueriesIndex], Legacy[LegacyIndex])))
			{
				const FIdentifierLine& QueriesLine = Queries[QueriesIndex].Line;
				if (QueriesLine.bMayBeNoUse)
				{
					// A line the legacy side may not have, which the queries do not know: not handled
					GetTotals(QueriesLine).AddNotHandled(GetNotHandledReason(QueriesLine));
					Print("not handled", Queries[QueriesIndex], uLang::CUTF8String(), GetResolutionText(QueriesLine));
				}
				else
				{
					++GetTotals(QueriesLine).NumQueriesOnly;
					Print("queries only", Queries[QueriesIndex], uLang::CUTF8String(), GetResolutionText(QueriesLine));
				}
				++QueriesIndex;
				continue;
			}

			const FIdentifierLine& LegacyLine = Legacy[LegacyIndex].Line;
			const FIdentifierLine& QueriesLine = Queries[QueriesIndex].Line;
			const uLang::CUTF8String Reason = GetNotHandledReason(QueriesLine);
			FIdentifierTotals& Totals = GetTotals(QueriesLine);
			const char* Outcome = "different";

			// A name the queries find no definition of, or several, where the legacy compiler has one: an answer of the queries
			const bool bNoneOrSeveral = QueriesLine.NotHandled == EIdentifierNotHandled::NothingFound || QueriesLine.NotHandled == EIdentifierNotHandled::MoreThanOne;
			const bool bLegacyHasDefinition = LegacyLine.Resolution != "error" && LegacyLine.Resolution != "unresolved";
			if (Reason.IsFilled() && !(bNoneOrSeveral && bLegacyHasDefinition))
			{
				Totals.AddNotHandled(Reason);
				Outcome = "not handled";
			}
			else if (Reason.IsFilled() && QueriesLine.NotHandled == EIdentifierNotHandled::MoreThanOne && FCStringAnsi::Strncmp(LegacyLine.Resolution.AsCString(), "function ", 9) == 0)
			{
				// The queries do not choose among the functions of a name that is called in type position
				Totals.AddKnownDifference("function of an overloaded name in type position");
				Outcome = "known difference";
			}
			else if (Reason.IsFilled())
			{
				++Totals.NumDifferent;
			}
			else if (QueriesLine.bBeforeLocal && LegacyLine.Resolution != "error")
			{
				// The legacy compiler has not made the local where it analyzes the use, and means what it finds without it
				Totals.AddExpected("use before a local");
				Outcome = "expected";
			}
			else if (QueriesLine.bVariantValueDomain && LegacyLine.Resolution == "unresolved")
			{
				// The legacy compiler keeps no node of the value domain of a variant: its side has no answer to compare with
				Totals.AddExpected("value domain of a union variant");
				Outcome = "expected";
			}
			else if (IsSameResolution(QueriesLine, LegacyLine.Resolution))
			{
				++Totals.NumSame;
				Totals.NumSameButInstantiatedType += LegacyLine.bInstantiatedType ? 1 : 0;
				Outcome = "same";
			}
			else if (IsRejectedDefinition(QueriesLine, LegacyLine.Resolution) && IsAtGlitch(Queries[QueriesIndex]))
			{
				Totals.AddExpected("use that Legacy reports and resolves");
				Outcome = "expected";
			}
			else if (IsRejectedDefinition(QueriesLine, LegacyLine.Resolution) && ReportedDefinitions.Contains(uLang::CUTF8String(SkipDefinitionKind(QueriesLine.Resolution.AsCString()))))
			{
				Totals.AddExpected("use of a definition that Legacy reports at another use of it");
				Outcome = "expected";
			}
			else if (IsRejectedDefinition(QueriesLine, LegacyLine.Resolution) && IsDataReportedBefore(Queries[QueriesIndex], LegacyLine.Resolution))
			{
				Totals.AddExpected("use of data whose declaration Legacy reports");
				Outcome = "expected";
			}
			else if (IsSameButForWeakMapAlias(QueriesLine, LegacyLine.Resolution))
			{
				Totals.AddExpected("alias in the weak map of a module `var`");
				Outcome = "expected";
			}
			else if (IsSameButForMethodVariables(QueriesLine, LegacyLine.Resolution))
			{
				// The legacy compiler relates the instance it makes anew to the one written by their members, which have the
				// flow types of the call in it. Here two instances are related by their arguments alone.
				Totals.AddExpected("instance of its class in the type of a method with type variables");
				Outcome = "expected";
			}
			else if (IsSameButForInstancePayload(QueriesLine, LegacyLine.Resolution))
			{
				Totals.AddExpected("constructor type of an instance payload");
				Outcome = "expected";
			}
			else if (IsSameButForInstanceBody(QueriesLine, LegacyLine))
			{
				// The legacy compiler makes the one call of the body for every use of such a function, and what the uses hold
				// the function's type against flows into the type variables of that call
				Totals.AddExpected("call that is the body of a function with no return type and no parameter");
				Outcome = "expected";
			}
			else if (IsSameButForConstructedInstance(QueriesLine, LegacyLine))
			{
				// The legacy compiler's return types of such a function hold the type variables of the call, and what a use
				// of the function's result is held against flows into them
				Totals.AddExpected("archetype of a call that is the body of a constructor function with no return type");
				Outcome = "expected";
			}
			else if (IsSameButForUntypedBinding(QueriesLine, LegacyLine.Resolution)
				|| (QueriesLine.bUntypedBinding && QueriesLine.Kind == EIdentifierLineKind::Identifier && LegacyLine.Resolution == "error"))
			{
				// The legacy compiler analyzes the result of an arm while a binding with no annotation has the unknown type,
				// and gives the binding the type of the payload after it: a member of the binding is an error there. Here
				// the binding has that type from the start.
				Totals.AddExpected("result of an arm with a binding that has no type of its own");
				Outcome = "expected";
			}
			else
			{
				++Totals.NumDifferent;
			}
			Print(Outcome, Legacy[LegacyIndex], LegacyLine.Resolution, GetResolutionText(QueriesLine));
			++LegacyIndex;
			++QueriesIndex;
		}
	}

	// "ident int -> type alias (/Verse.org/Verse:)int", "expr (IntLiteral 3:10) -> ..", with what the queries have where that is
	// something else
	static uLang::CUTF8String DescribeIdentifier(const FPlacedIdentifier& Identifier, const uLang::CUTF8String& LegacyResolution, const uLang::CUTF8String& QueriesResolution)
	{
		const char* Kind = ToString(Identifier.Line.Kind);
		if (LegacyResolution.IsEmpty() || LegacyResolution == QueriesResolution)
		{
			return uLang::CUTF8String("%s %s -> %s", Kind, Identifier.Line.Text.AsCString(), QueriesResolution.AsCString());
		}
		if (QueriesResolution.IsEmpty())
		{
			return uLang::CUTF8String("%s %s -> %s", Kind, Identifier.Line.Text.AsCString(), LegacyResolution.AsCString());
		}
		return uLang::CUTF8String("%s %s -> %s  queries: %s", Kind, Identifier.Line.Text.AsCString(), LegacyResolution.AsCString(), QueriesResolution.AsCString());
	}

	static bool IsRelationBefore(const FTypeRelationFact& A, const FTypeRelationFact& B)
	{
		if (A.Path != B.Path)
		{
			return A.Path < B.Path;
		}
		if (A.Row != B.Row)
		{
			return A.Row < B.Row;
		}
		if (A.Column != B.Column)
		{
			return A.Column < B.Column;
		}
		return A.Relation < B.Relation;
	}

	// Whether Text, the dump of a type, is an instance of a parametric type: "Class(<definition> [t := .. / ..])"
	static bool IsInstanceDump(const FString& Text)
	{
		return Text.StartsWith(TEXT("Class("), ESearchCase::CaseSensitive) && Text.EndsWith(TEXT("])"), ESearchCase::CaseSensitive);
	}

	// Text, a part of the dump of a type that ends with a bracket, as what is before the bracket's content and the items of
	// the content, which ", " and " / " separate. False of a part with no bracket at its end.
	static bool SplitDump(const FString& Text, FString& OutHead, TArray<FString>& OutItems)
	{
		const auto IsOpen = [](TCHAR Char) { return Char == TEXT('(') || Char == TEXT('[') || Char == TEXT('{'); };
		const auto IsClose = [](TCHAR Char) { return Char == TEXT(')') || Char == TEXT(']') || Char == TEXT('}'); };
		if (Text.IsEmpty() || !IsClose(Text[Text.Len() - 1]))
		{
			return false;
		}

		int32 Open = Text.Len() - 1;
		for (int32 Depth = 0; Open >= 0; --Open)
		{
			Depth += IsClose(Text[Open]) ? 1 : IsOpen(Text[Open]) ? -1 : 0;
			if (Depth == 0)
			{
				break;
			}
		}
		if (Open < 0)
		{
			return false;
		}

		OutHead = Text.Left(Open + 1);
		int32 ItemStart = Open + 1;
		const int32 End = Text.Len() - 1;
		for (int32 Index = ItemStart, Depth = 0; Index < End; ++Index)
		{
			Depth += IsOpen(Text[Index]) ? 1 : IsClose(Text[Index]) ? -1 : 0;
			const int32 SeparatorLen = Depth != 0 ? 0 : FCString::Strncmp(&Text[Index], TEXT(", "), 2) == 0 ? 2 : FCString::Strncmp(&Text[Index], TEXT(" / "), 3) == 0 ? 3 : 0;
			if (SeparatorLen > 0)
			{
				OutItems.Add(Text.Mid(ItemStart, Index - ItemStart));
				ItemStart = Index + SeparatorLen;
				Index = ItemStart - 1;
			}
		}
		OutItems.Add(Text.Mid(ItemStart, End - ItemStart));
		return true;
	}

	// Text, the dump of a type, with no alias around it: of "Alias(<name>, <type>)" the type
	static FString RemoveAliases(const FString& Text)
	{
		FString Result = Text;
		while (Result.StartsWith(TEXT("Alias("), ESearchCase::CaseSensitive))
		{
			FString Head;
			TArray<FString> Items;
			if (!SplitDump(Result, Head, Items) || Head != TEXT("Alias(") || Items.Num() != 2)
			{
				break;
			}
			Result = Items[1];
		}
		return Result;
	}

	// Whether Legacy and Queries, the dumps of two types, differ only where the queries have an instance of a parametric type,
	// alone or by an alias, and the legacy compiler has an instance of that type with other arguments, or `false`: what it
	// has where it finds neither of two instances below the other
	static bool DiffersByInstances(const FString& Legacy, const FString& Queries)
	{
		if (Legacy == Queries)
		{
			return true;
		}
		if (const FString QueriesType = RemoveAliases(Queries); IsInstanceDump(QueriesType))
		{
			const auto GetDefinition = [](const FString& Instance) { return Instance.Left(Instance.Find(TEXT(" ["), ESearchCase::CaseSensitive)); };
			const FString LegacyType = RemoveAliases(Legacy);
			return LegacyType == TEXT("False") || (IsInstanceDump(LegacyType) && LegacyType != QueriesType && GetDefinition(LegacyType) == GetDefinition(QueriesType));
		}

		FString LegacyHead;
		FString QueriesHead;
		TArray<FString> LegacyItems;
		TArray<FString> QueriesItems;
		if (IsInstanceDump(Legacy) || !SplitDump(Legacy, LegacyHead, LegacyItems) || !SplitDump(Queries, QueriesHead, QueriesItems) || LegacyHead != QueriesHead
			|| LegacyItems.Num() != QueriesItems.Num())
		{
			return false;
		}
		for (int32 Index = 0; Index < LegacyItems.Num(); ++Index)
		{
			if (!DiffersByInstances(LegacyItems[Index], QueriesItems[Index]))
			{
				return false;
			}
		}
		return true;
	}

	// Whether a relation with two answers differs by a rule the two sides do not share: the legacy compiler relates two
	// instances of one parametric type by the `castable` and `concrete` flags of their arguments too, and the queries do not.
	// So where the two types have such a pair (HasInstancePair), and on each side differ in such instances alone, the legacy
	// compiler says no and the queries yes, and its join or meet differs from theirs in an instance alone. Whether two types
	// are distinct is not handled there, and never this.
	static bool IsExpectedRelation(const FTypeRelationFact& LegacyFact, const FQueriesRelationFact& QueriesFact)
	{
		if (!QueriesFact.bInstancePair || !QueriesFact.bSameButInstances || !LegacyFact.bSameButInstances)
		{
			return false;
		}

		const auto IsRelation = [&QueriesFact](const char* Relation) { return FCStringAnsi::Strncmp(QueriesFact.Relation.AsCString(), Relation, FCStringAnsi::Strlen(Relation)) == 0; };
		if (IsRelation("subtype ") || IsRelation("supertype ") || IsRelation("equivalent ") || IsRelation("matches "))
		{
			return FCStringAnsi::Strcmp(LegacyFact.Answer.AsCString(), "no") == 0 && FCStringAnsi::Strcmp(QueriesFact.Answer.AsCString(), "yes") == 0;
		}
		if (IsRelation("join ") || IsRelation("meet "))
		{
			return DiffersByInstances(FString(UTF8_TO_TCHAR(RemoveFlowTypes(LegacyFact.Answer).AsCString())), FString(UTF8_TO_TCHAR(QueriesFact.Answer.AsCString())));
		}
		return false;
	}

	// Whether a relation with two answers is of the negative type of the signature of a function of a ring of bodies, whose
	// return type the two sides have two answers for: `matches`, which alone reads the negative type of the second of the
	// two, where the facts of that signature differ by that return type alone (FlowedReturnTypePlaces, of
	// IsFlowedNegativeReturnType)
	static bool IsBodyRingRelation(const FTypeRelationFact& LegacyFact, const FQueriesRelationFact& QueriesFact, const TArray<FSemaFact>& FlowedReturnTypePlaces)
	{
		return QueriesFact.bBodyRingSignature && IsFlowedReturnTypeRelation(LegacyFact, QueriesFact, FlowedReturnTypePlaces);
	}

	// Whether a relation with two answers is `matches`, which alone reads the negative type of the second of the two, where
	// the facts of the signature of the second differ by the return type of its negative type alone (Places, of the fact
	// comparison)
	static bool IsFlowedReturnTypeRelation(const FTypeRelationFact& LegacyFact, const FQueriesRelationFact& QueriesFact, const TArray<FSemaFact>& Places)
	{
		const auto IsYesOrNo = [](const uLang::CUTF8String& Answer) { return FCStringAnsi::Strcmp(Answer.AsCString(), "yes") == 0 || FCStringAnsi::Strcmp(Answer.AsCString(), "no") == 0; };
		return FCStringAnsi::Strncmp(QueriesFact.Relation.AsCString(), "matches ", 8) == 0 && IsYesOrNo(LegacyFact.Answer) && IsYesOrNo(QueriesFact.Answer)
			&& Places.ContainsByPredicate([&QueriesFact](const FSemaFact& Place) { return Place.Path == QueriesFact.Path && Place.Row == QueriesFact.NextRow && Place.Column == QueriesFact.NextColumn; });
	}

	// The relations of the two sides joined by where they are and what they relate, one line each: `same`, `different`,
	// `not handled` where the queries say so, `legacy only` or `queries only`. A line whose answers are the same once each
	// flow type of the legacy side is its child is `same`. A line with two answers is `expected`, and not `different`, by
	// IsExpectedRelation, IsBodyRingRelation and IsFlowedReturnTypeRelation of the functions with no parameter.
	void CompareTypeRelations(TArray<FTypeRelationFact>& Legacy, TArray<FQueriesRelationFact>& Queries, const TArray<FSemaFact>& FlowedReturnTypePlaces,
		const TArray<FSemaFact>& NoParameterReturnTypePlaces, FIdentifierTotals& Totals)
	{
		static const char NotHandledPrefix[] = "not handled: ";

		Legacy.StableSort(&IsRelationBefore);
		Queries.StableSort(&IsRelationBefore);

		const uLang::CUTF8String* Path = nullptr;
		const auto Print = [&Path](const char* Outcome, const FTypeRelationFact& Fact, const uLang::CUTF8String& Text)
		{
			if (Path == nullptr || *Path != Fact.Path)
			{
				Path = &Fact.Path;
				UE_LOGF(LogVerseTestIncremental, Display, "    %s", Fact.Path.AsCString());
			}
			UE_LOGF(LogVerseTestIncremental, Display, "      %-12s  %d:%d  %s", Outcome, Fact.Row, Fact.Column, Text.AsCString());
		};

		int32 LegacyIndex = 0;
		int32 QueriesIndex = 0;
		while (LegacyIndex < Legacy.Num() || QueriesIndex < Queries.Num())
		{
			const bool bHasLegacy = LegacyIndex < Legacy.Num();
			const bool bHasQueries = QueriesIndex < Queries.Num();
			if (bHasLegacy && (!bHasQueries || IsRelationBefore(Legacy[LegacyIndex], Queries[QueriesIndex])))
			{
				const FTypeRelationFact& Fact = Legacy[LegacyIndex++];
				++Totals.NumLegacyOnly;
				Print("legacy only", Fact, uLang::CUTF8String("%s: %s", Fact.Relation.AsCString(), Fact.Answer.AsCString()));
				continue;
			}
			if (bHasQueries && (!bHasLegacy || IsRelationBefore(Queries[QueriesIndex], Legacy[LegacyIndex])))
			{
				const FTypeRelationFact& Fact = Queries[QueriesIndex++];
				++Totals.NumQueriesOnly;
				Print("queries only", Fact, uLang::CUTF8String("%s: %s", Fact.Relation.AsCString(), Fact.Answer.AsCString()));
				continue;
			}

			const FTypeRelationFact& LegacyFact = Legacy[LegacyIndex++];
			const FQueriesRelationFact& QueriesFact = Queries[QueriesIndex++];
			if (LegacyFact.Answer == QueriesFact.Answer)
			{
				++Totals.NumSame;
				Print("same", LegacyFact, uLang::CUTF8String("%s: %s", LegacyFact.Relation.AsCString(), LegacyFact.Answer.AsCString()));
				continue;
			}

			const char* Outcome = "different";
			if (FCStringAnsi::Strncmp(QueriesFact.Answer.AsCString(), NotHandledPrefix, UE_ARRAY_COUNT(NotHandledPrefix) - 1) == 0)
			{
				Totals.AddNotHandled(uLang::CUTF8String("%s", QueriesFact.Answer.AsCString() + UE_ARRAY_COUNT(NotHandledPrefix) - 1));
				Outcome = "not handled";
			}
			else if (RemoveFlowTypes(LegacyFact.Answer) == QueriesFact.Answer)
			{
				++Totals.NumSame;
				++Totals.NumSameButFlowType;
				Outcome = "same";
			}
			else if (IsExpectedRelation(LegacyFact, QueriesFact))
			{
				Totals.AddExpected("flags of an instance's argument");
				Outcome = "expected";
			}
			else if (IsBodyRingRelation(LegacyFact, QueriesFact, FlowedReturnTypePlaces))
			{
				Totals.AddExpected("negative return type of a parametric type called in its own class");
				Outcome = "expected";
			}
			else if (IsFlowedReturnTypeRelation(LegacyFact, QueriesFact, NoParameterReturnTypePlaces))
			{
				Totals.AddExpected("negative return type of a function with no return type and no parameter");
				Outcome = "expected";
			}
			else if (const uLang::CUTF8String LegacyAnswer = RemoveFlowTypes(LegacyFact.Answer); LegacyAnswer != LegacyFact.Answer && IsSameButForWeakMapAliases(LegacyAnswer, QueriesFact.Answer, TArray<FString>()))
			{
				Totals.AddExpected("alias in the weak map of a module `var`");
				Outcome = "expected";
			}
			else
			{
				++Totals.NumDifferent;
			}
			Print(Outcome, LegacyFact, uLang::CUTF8String("%s: %s  queries: %s", LegacyFact.Relation.AsCString(), LegacyFact.Answer.AsCString(), QueriesFact.Answer.AsCString()));
		}
	}

	// A line of a digest
	struct FDigestLine
	{
		// The names of the definitions the line is in and of the one it is of, "Outer/c/F": not where the line is, as the
		// order of the definitions of a scope is not compared
		FString Key;
		FString Text;

		// Which definition of its side the line is of, counted from the first of the text
		int32 Definition = INDEX_NONE;

		// A comment or a prefix attribute on a line of its own, before the line of its definition
		bool bPrefix = false;
	};

	// What the queries' digest does not print of a definition
	struct FDigestNotHandled
	{
		FString Key;
		FString Reason;

		// The line the queries print of the definition, which is not compared
		FString Text;

		// The module the definition is directly in, whose `using` lines what it names adds to: empty for the root module
		FString ModuleKey;

		// The legacy compiler may print no such definition
		bool bIfAny = false;

		// With what is in the definition, which is not printed
		bool bWhole = false;
	};

	struct FDigestLines
	{
		TArray<FDigestLine> Lines;
		TArray<FDigestNotHandled> NotHandled;
	};

	// The name of the definition a line of a digest is of: "F" of "(/p:)F<public>(X:int):int", "using" of "using {/p}", "E" of
	// "@a E". Empty of a line of prefix attributes alone.
	static FString GetDigestLineName(const FString& Line)
	{
		int32 Index = 0;
		const auto SkipSpaces = [&Line, &Index]()
		{
			while (Index < Line.Len() && Line[Index] == TEXT(' '))
			{
				++Index;
			}
		};
		// Index is at Open: to after the Close that ends it. A string in it is no part of the nesting.
		const auto SkipGroup = [&Line, &Index](TCHAR Open, TCHAR Close)
		{
			int32 Depth = 0;
			for (; Index < Line.Len(); ++Index)
			{
				if (Line[Index] == TEXT('"'))
				{
					for (++Index; Index < Line.Len() && Line[Index] != TEXT('"'); ++Index)
					{
						Index += Line[Index] == TEXT('\\') ? 1 : 0;
					}
					continue;
				}
				Depth += Line[Index] == Open ? 1 : Line[Index] == Close ? -1 : 0;
				if (Depth == 0)
				{
					++Index;
					return;
				}
			}
		};
		const auto IsNameChar = [](TCHAR Char) { return FChar::IsAlnum(Char) || Char == TEXT('_'); };
		const auto ReadName = [&Line, &Index, &IsNameChar]() -> FString
		{
			const int32 Begin = Index;
			while (Index < Line.Len() && IsNameChar(Line[Index]))
			{
				++Index;
			}
			return Line.Mid(Begin, Index - Begin);
		};

		// The prefix attributes of an enumerator are on its line: "@a", "@(/p:)a", "@a(..)", "@a {..}"
		while (Index < Line.Len() && Line[Index] == TEXT('@'))
		{
			++Index;
			if (Index < Line.Len() && Line[Index] == TEXT('('))
			{
				SkipGroup(TEXT('('), TEXT(')'));
			}
			ReadName();
			if (Index < Line.Len() && Line[Index] == TEXT('('))
			{
				SkipGroup(TEXT('('), TEXT(')'));
			}
			SkipSpaces();
			if (Index < Line.Len() && Line[Index] == TEXT('{'))
			{
				SkipGroup(TEXT('{'), TEXT('}'));
				SkipSpaces();
			}
		}

		// "var<private> X", "live X"
		for (;;)
		{
			const int32 Begin = Index;
			const FString Word = ReadName();
			if ((Word != TEXT("var") && Word != TEXT("live")) || Index >= Line.Len() || (Line[Index] != TEXT(' ') && Line[Index] != TEXT('<')))
			{
				Index = Begin;
				break;
			}
			while (Index < Line.Len() && Line[Index] == TEXT('<'))
			{
				SkipGroup(TEXT('<'), TEXT('>'));
			}
			SkipSpaces();
		}

		// A qualifier "(/p:)", and the left parameter of an extension method "(X:int).F"
		while (Index < Line.Len() && Line[Index] == TEXT('('))
		{
			SkipGroup(TEXT('('), TEXT(')'));
			if (Index < Line.Len() && Line[Index] == TEXT('.'))
			{
				++Index;
			}
		}

		FString Name = ReadName();
		if (Name == TEXT("operator") && Index < Line.Len() && Line[Index] == TEXT('\''))
		{
			const int32 Begin = Index++;
			while (Index < Line.Len() && Line[Index] != TEXT('\''))
			{
				++Index;
			}
			Name += Line.Mid(Begin, Index + 1 - Begin);
		}
		return Name;
	}

	// The lines of a digest, each with the definition it is of. A definition that follows a line of GDigestNotHandledPrefix
	// has its comments and prefix attributes as lines, and the reason in place of its own line. Used of both sides.
	static void ParseDigest(const uLang::CUTF8String& Text, FDigestLines& OutLines)
	{
		static constexpr int32 IndentSize = 4;
		const FString NotHandledPrefix(GDigestNotHandledPrefix);
		const FString NotHandledIfAnyPrefix(GDigestNotHandledIfAnyPrefix);

		TArray<FString> Lines;
		ToFString(Text).ParseIntoArrayLines(Lines);

		// The names of the definitions the line is in, and which of them are modules
		TArray<FString> Chain;
		TArray<bool> ChainIsModule;

		// The lines before the line of a definition that are of it: its comments and its prefix attributes
		TArray<FString> PrefixLines;
		TOptional<FDigestNotHandled> NotHandled;
		int32 NumDefinitions = 0;
		for (const FString& Line : Lines)
		{
			int32 NumSpaces = 0;
			while (NumSpaces < Line.Len() && Line[NumSpaces] == TEXT(' '))
			{
				++NumSpaces;
			}
			const FString Trimmed = Line.Mid(NumSpaces).TrimEnd();
			if (Trimmed.IsEmpty())
			{
				continue;
			}

			const int32 Depth = NumSpaces / IndentSize;
			if (Chain.Num() > Depth)
			{
				Chain.SetNum(Depth);
				ChainIsModule.SetNum(Depth);
			}
			const FString ScopeKey = FString::Join(Chain, TEXT("/"));

			if (Trimmed.StartsWith(NotHandledIfAnyPrefix, ESearchCase::CaseSensitive))
			{
				NotHandled = FDigestNotHandled{FString(), Trimmed.Mid(NotHandledIfAnyPrefix.Len()), FString(), FString(), true};
				continue;
			}
			if (Trimmed.StartsWith(NotHandledPrefix, ESearchCase::CaseSensitive))
			{
				NotHandled = FDigestNotHandled{FString(), Trimmed.Mid(NotHandledPrefix.Len()), FString(), FString(), false};
				continue;
			}
			if (Trimmed.StartsWith(TEXT("# Verse path:"), ESearchCase::CaseSensitive))
			{
				// Of the package, before whatever definition is first
				OutLines.Lines.Add(FDigestLine{ScopeKey, Trimmed, NumDefinitions++, false});
				continue;
			}

			const FString Name = Trimmed[0] == TEXT('#') ? FString() : GetDigestLineName(Trimmed);
			if (Trimmed[0] == TEXT('#') || (Trimmed[0] == TEXT('@') && Name.IsEmpty()))
			{
				PrefixLines.Add(Trimmed);
				continue;
			}

			const FString Key = ScopeKey.IsEmpty() ? Name : ScopeKey + TEXT("/") + Name;
			const int32 Definition = NumDefinitions++;
			for (const FString& PrefixLine : PrefixLines)
			{
				OutLines.Lines.Add(FDigestLine{Key, PrefixLine, Definition, true});
			}
			if (NotHandled.IsSet())
			{
				NotHandled->Key = Key;
				NotHandled->Text = Trimmed;
				NotHandled->ModuleKey = FString::Join(MakeArrayView(Chain.GetData(), ChainIsModule.FindLast(true) + 1), TEXT("/"));
				NotHandled->bWhole = Trimmed == Name;
				OutLines.NotHandled.Add(NotHandled.GetValue());
			}
			else
			{
				OutLines.Lines.Add(FDigestLine{Key, Trimmed, Definition, false});
			}
			PrefixLines.Reset();
			NotHandled.Reset();
			Chain.Add(Name);
			ChainIsModule.Add(Trimmed.EndsWith(TEXT(" := module:"), ESearchCase::CaseSensitive));
		}
	}

	static bool IsDigestLineBefore(const FDigestLine& A, const FDigestLine& B)
	{
		const int32 Order = A.Key.Compare(B.Key, ESearchCase::CaseSensitive);
		return Order != 0 ? Order < 0 : A.Text.Compare(B.Text, ESearchCase::CaseSensitive) < 0;
	}

	// The lines of the digests of the two sides joined by the definition each is of and its text, one line each: `same`;
	// `different`, two lines of one definition; `not handled`, a line of Legacy's the queries say they do not print;
	// `legacy only` or `queries only`. A line of GDigestNotHandledPrefix says so of one definition of Legacy's of its name,
	// the line of the definition and its comments and prefix attributes, and where the queries print the name alone of what
	// is in it; of a `using`, of the one with its text. A `using` of Legacy's that is left is `not handled` where a
	// definition that is directly in its module has such a line: what that names is not known.
	static void CompareDigests(const uLang::CUTF8String& LegacyText, const uLang::CUTF8String& QueriesText, FIdentifierTotals& Totals)
	{
		static const TCHAR UsingName[] = TEXT("using");

		FDigestLines Legacy;
		FDigestLines Queries;
		ParseDigest(LegacyText, Legacy);
		ParseDigest(QueriesText, Queries);
		Legacy.Lines.StableSort(&IsDigestLineBefore);
		Queries.Lines.StableSort(&IsDigestLineBefore);

		const auto Print = [](const char* Outcome, const FString& Key, const FString& Text)
		{
			UE_LOGF(LogVerseTestIncremental, Display, "      %-12s  %ls  |  %ls", Outcome, *Key, *Text);
		};

		// The lines that are on both sides, and the rest of each side
		TArray<FDigestLine> LegacyRest;
		TArray<FDigestLine> QueriesRest;
		int32 LegacyIndex = 0;
		int32 QueriesIndex = 0;
		while (LegacyIndex < Legacy.Lines.Num() || QueriesIndex < Queries.Lines.Num())
		{
			const bool bHasLegacy = LegacyIndex < Legacy.Lines.Num();
			const bool bHasQueries = QueriesIndex < Queries.Lines.Num();
			if (bHasLegacy && (!bHasQueries || IsDigestLineBefore(Legacy.Lines[LegacyIndex], Queries.Lines[QueriesIndex])))
			{
				LegacyRest.Add(Legacy.Lines[LegacyIndex++]);
			}
			else if (bHasQueries && (!bHasLegacy || IsDigestLineBefore(Queries.Lines[QueriesIndex], Legacy.Lines[LegacyIndex])))
			{
				QueriesRest.Add(Queries.Lines[QueriesIndex++]);
			}
			else
			{
				++Totals.NumSame;
				Print("same", Legacy.Lines[LegacyIndex].Key, Legacy.Lines[LegacyIndex].Text);
				++LegacyIndex;
				++QueriesIndex;
			}
		}

		const auto IsUsing = [](const FString& Key)
		{
			return Key == UsingName || Key.EndsWith(FString(TEXT("/")) + UsingName, ESearchCase::CaseSensitive);
		};

		// A line of the queries that is left of the definition Key and is paired with no line of Legacy's yet: its index in
		// QueriesRest, INDEX_NONE if there is none
		TArray<bool> QueriesPaired;
		QueriesPaired.SetNumZeroed(QueriesRest.Num());
		const auto PairQueriesLine = [&QueriesRest, &QueriesPaired](const FString& Key, bool bPrefix) -> int32
		{
			for (int32 Index = 0; Index < QueriesRest.Num(); ++Index)
			{
				if (!QueriesPaired[Index] && QueriesRest[Index].bPrefix == bPrefix && QueriesRest[Index].Key == Key)
				{
					QueriesPaired[Index] = true;
					return Index;
				}
			}
			return INDEX_NONE;
		};

		// Of each definition of Legacy's whose line is left: the line of the queries it differs from, or the line that says
		// why the queries do not print it. Such a line says so of one definition of its name: of those with the name, the
		// one whose line starts most like what the queries print after it, and of a `using` the one with that text.
		struct FClaim
		{
			int32 NumSameChars = 0;
			int32 LegacyDefinition = INDEX_NONE;
			int32 NotHandled = INDEX_NONE;
		};
		TMap<int32, int32> DifferentFrom;
		TArray<FClaim> Candidates;
		for (const FDigestLine& LegacyLine : LegacyRest)
		{
			if (LegacyLine.bPrefix)
			{
				continue;
			}
			const bool bUsing = IsUsing(LegacyLine.Key);
			if (!bUsing)
			{
				const int32 QueriesLine = PairQueriesLine(LegacyLine.Key, false);
				if (QueriesLine != INDEX_NONE)
				{
					DifferentFrom.Add(LegacyLine.Definition, QueriesLine);
					continue;
				}
			}

			for (int32 Index = 0; Index < Queries.NotHandled.Num(); ++Index)
			{
				const FDigestNotHandled& NotHandled = Queries.NotHandled[Index];
				if (NotHandled.Key != LegacyLine.Key || (bUsing && NotHandled.Text != LegacyLine.Text))
				{
					continue;
				}
				int32 NumSameChars = 0;
				while (NumSameChars < NotHandled.Text.Len() && NumSameChars < LegacyLine.Text.Len() && NotHandled.Text[NumSameChars] == LegacyLine.Text[NumSameChars])
				{
					++NumSameChars;
				}
				Candidates.Add(FClaim{NumSameChars, LegacyLine.Definition, Index});
			}
		}
		Candidates.StableSort([](const FClaim& A, const FClaim& B) { return A.NumSameChars > B.NumSameChars; });

		TMap<int32, int32> NotHandledBy;
		TArray<bool> Claims;
		Claims.SetNumZeroed(Queries.NotHandled.Num());
		for (const FClaim& Candidate : Candidates)
		{
			if (!Claims[Candidate.NotHandled] && !NotHandledBy.Contains(Candidate.LegacyDefinition))
			{
				Claims[Candidate.NotHandled] = true;
				NotHandledBy.Add(Candidate.LegacyDefinition, Candidate.NotHandled);
			}
		}

		// Why the queries print nothing of what is in the definition Key is in, null if they do not say
		const auto FindWhole = [&Queries](const FString& Key) -> const FDigestNotHandled*
		{
			return Queries.NotHandled.FindByPredicate([&Key](const FDigestNotHandled& Other)
			{
				return Other.bWhole && Key.Len() > Other.Key.Len() && Key[Other.Key.Len()] == TEXT('/') && Key.StartsWith(Other.Key, ESearchCase::CaseSensitive);
			});
		};

		struct FRow
		{
			const char* Outcome = nullptr;
			FString Key;
			FString Text;
		};
		TArray<FRow> Rows;
		for (const FDigestLine& LegacyLine : LegacyRest)
		{
			if (const int32* NotHandled = NotHandledBy.Find(LegacyLine.Definition))
			{
				const FString& Reason = Queries.NotHandled[*NotHandled].Reason;
				Totals.AddNotHandled(ToUtf8String(Reason));
				Rows.Add(FRow{"not handled", LegacyLine.Key, LegacyLine.Text + TEXT("  queries: ") + Reason});
			}
			else if (const int32* QueriesLine = LegacyLine.bPrefix ? nullptr : DifferentFrom.Find(LegacyLine.Definition))
			{
				++Totals.NumDifferent;
				Rows.Add(FRow{"different", LegacyLine.Key, LegacyLine.Text + TEXT("  queries: ") + QueriesRest[*QueriesLine].Text});
			}
			else if (const FDigestNotHandled* Whole = FindWhole(LegacyLine.Key))
			{
				Totals.AddNotHandled(ToUtf8String(Whole->Reason));
				Rows.Add(FRow{"not handled", LegacyLine.Key, LegacyLine.Text + TEXT("  queries: ") + Whole->Reason});
			}
			else if (!LegacyLine.bPrefix && IsUsing(LegacyLine.Key))
			{
				// What a definition that is not handled names is not known: a `using` of its module may be for it. The
				// legacy compiler keeps them by module (GenerateForModule, LegacyDigestGenerator.cpp).
				const FString ModuleKey = LegacyLine.Key.LeftChop(FCString::Strlen(UsingName)).LeftChop(1);
				if (Queries.NotHandled.ContainsByPredicate([&ModuleKey, &IsUsing](const FDigestNotHandled& Other) { return !IsUsing(Other.Key) && Other.ModuleKey == ModuleKey; }))
				{
					Totals.AddNotHandled(uLang::CUTF8String("a `using` of a module with a definition that is not handled"));
					Rows.Add(FRow{"not handled", LegacyLine.Key, LegacyLine.Text});
				}
				else
				{
					++Totals.NumLegacyOnly;
					Rows.Add(FRow{"legacy only", LegacyLine.Key, LegacyLine.Text});
				}
			}
			else if (const int32 QueriesPrefixLine = LegacyLine.bPrefix ? PairQueriesLine(LegacyLine.Key, true) : INDEX_NONE; QueriesPrefixLine != INDEX_NONE)
			{
				++Totals.NumDifferent;
				Rows.Add(FRow{"different", LegacyLine.Key, LegacyLine.Text + TEXT("  queries: ") + QueriesRest[QueriesPrefixLine].Text});
			}
			else
			{
				++Totals.NumLegacyOnly;
				Rows.Add(FRow{"legacy only", LegacyLine.Key, LegacyLine.Text});
			}
		}
		for (int32 Index = 0; Index < QueriesRest.Num(); ++Index)
		{
			if (!QueriesPaired[Index])
			{
				++Totals.NumQueriesOnly;
				Rows.Add(FRow{"queries only", QueriesRest[Index].Key, QueriesRest[Index].Text});
			}
		}

		// A definition the queries say Legacy prints, of which Legacy has no line
		for (int32 Index = 0; Index < Queries.NotHandled.Num(); ++Index)
		{
			const FDigestNotHandled& NotHandled = Queries.NotHandled[Index];
			if (!NotHandled.bIfAny && !Claims[Index])
			{
				++Totals.NumQueriesOnly;
				Rows.Add(FRow{"queries only", NotHandled.Key, FString(GDigestNotHandledPrefix) + NotHandled.Reason});
			}
		}

		Rows.StableSort([](const FRow& A, const FRow& B) { return A.Key.Compare(B.Key, ESearchCase::CaseSensitive) < 0; });
		for (const FRow& Row : Rows)
		{
			Print(Row.Outcome, Row.Key, Row.Text);
		}
	}

	// Where a fact of the legacy side had a flow type, and in which type of a data definition
	struct FFlowTypePlace
	{
		FSemaFact Place;
		bool bPositiveType = false;
		bool bNegativeType = false;
	};

	static bool IsSamePlace(const FSemaFact& A, const FSemaFact& B)
	{
		return A.Row == B.Row && A.Column == B.Column && A.Path == B.Path;
	}

	// Whether Fact, of the queries' side, is a glitch, "glitch 3502 to 4:8  <message>", and the legacy side has no glitch of the
	// code at its place
	static bool IsGlitchOfQueriesAlone(const FSemaFact& Fact, const TArray<FSemaFact>& LegacyFacts)
	{
		const char* Text = Fact.Text.AsCString();
		if (FCStringAnsi::Strncmp(Text, "glitch ", 7) != 0)
		{
			return false;
		}

		// "glitch 3502 "
		const char* CodeEnd = FCStringAnsi::Strchr(Text + 7, ' ');
		const int32 Length = CodeEnd != nullptr ? static_cast<int32>(CodeEnd - Text) + 1 : Fact.Text.ByteLen();
		return !LegacyFacts.ContainsByPredicate([&Fact, Text, Length](const FSemaFact& Legacy)
		{
			return IsSamePlace(Legacy, Fact) && FCStringAnsi::Strncmp(Legacy.Text.AsCString(), Text, Length) == 0;
		});
	}

	// Whether Fact, of the queries' side, is the 3588 of a use the dump marks as before a later local, "glitch 3588 to 5:11
	// Ambiguous identifier; could be (/p/F:)X or (/p:)X", whose two candidates are the definition the legacy side resolves
	// the use to and a local the legacy side reports the 3532 of after the use. The legacy compiler has not made the local
	// where it analyzes the use; the queries look a local up whatever its place.
	static bool IsAmbiguityBeforeLocal(const FSemaFact& Fact, const TArray<FSemaFact>& LegacyFacts, const TArray<FPlacedIdentifier>& LegacyIdentifiers, const TArray<FPlacedIdentifier>& QueriesIdentifiers)
	{
		FString Text(UTF8_TO_TCHAR(Fact.Text.AsCString()));
		FString Range;
		FString Candidates;
		FString First;
		FString Second;
		if (!Text.RemoveFromStart(TEXT("glitch 3588 to "), ESearchCase::CaseSensitive)
			|| !Text.Split(TEXT("  Ambiguous identifier; could be "), &Range, &Candidates, ESearchCase::CaseSensitive)
			|| !Candidates.Split(TEXT(" or "), &First, &Second, ESearchCase::CaseSensitive)
			|| Second.Contains(TEXT(" or "), ESearchCase::CaseSensitive))
		{
			return false;
		}

		const auto IsAtFact = [&Fact](const FPlacedIdentifier& Placed)
		{
			return Placed.Line.Kind == EIdentifierLineKind::Identifier && Placed.Line.Row == Fact.Row && Placed.Line.Column == Fact.Column && Placed.Path == Fact.Path;
		};
		const FPlacedIdentifier* QueriesUse = QueriesIdentifiers.FindByPredicate(IsAtFact);
		const FPlacedIdentifier* LegacyUse = LegacyIdentifiers.FindByPredicate(IsAtFact);
		if (QueriesUse == nullptr || !QueriesUse->Line.bBeforeLocal || LegacyUse == nullptr)
		{
			return false;
		}

		// "(/p:)X" of "data (/p:)X@File.verse:3:1"
		FString Other(UTF8_TO_TCHAR(SkipDefinitionKind(LegacyUse->Line.Resolution.AsCString())));
		int32 At = INDEX_NONE;
		if (!Other.FindLastChar(TEXT('@'), At))
		{
			return false;
		}
		Other.LeftInline(At);
		if (First == Second || (Other != First && Other != Second))
		{
			return false;
		}

		// "glitch 3532 to 7:14  The data (/p/F:)X in package Main is ambiguous with this definition:"
		const FString Local = FString::Printf(TEXT(" %s "), Other == First ? *Second : *First);
		return LegacyFacts.ContainsByPredicate([&Fact, &Local](const FSemaFact& Legacy)
		{
			return Legacy.Path == Fact.Path && (Legacy.Row > Fact.Row || (Legacy.Row == Fact.Row && Legacy.Column > Fact.Column))
				&& FCStringAnsi::Strncmp(Legacy.Text.AsCString(), "glitch 3532 ", 12) == 0
				&& FString(UTF8_TO_TCHAR(Legacy.Text.AsCString())).Contains(Local, ESearchCase::CaseSensitive);
		});
	}

	static bool HasFlowType(const FString& Text)
	{
		return Text.Contains(TEXT("Flow(positive, "), ESearchCase::CaseSensitive) || Text.Contains(TEXT("Flow(negative, "), ESearchCase::CaseSensitive);
	}

	// Of a fact of the legacy side, before its flow types are removed
	static FFlowTypePlace MakeFlowTypePlace(const FSemaFact& Fact)
	{
		FFlowTypePlace Result;
		Result.Place = Fact;
		const FString Text(UTF8_TO_TCHAR(Fact.Text.AsCString()));
		if (Text.StartsWith(TEXT("type structure "), ESearchCase::CaseSensitive))
		{
			FString Positive;
			FString Negative;
			if (Text.Split(TEXT("  negative "), &Positive, &Negative, ESearchCase::CaseSensitive))
			{
				Result.bPositiveType = HasFlowType(Positive);
				Result.bNegativeType = HasFlowType(Negative);
			}
		}
		return Result;
	}

	// "type identity A  negative B": A and B
	static bool ParseTypeIdentity(const uLang::CUTF8String& Text, uLang::CUTF8String OutNames[2])
	{
		FString Names(UTF8_TO_TCHAR(Text.AsCString()));
		FString Positive;
		FString Negative;
		if (!Names.RemoveFromStart(TEXT("type identity "), ESearchCase::CaseSensitive) || !Names.Split(TEXT("  negative "), &Positive, &Negative, ESearchCase::CaseSensitive))
		{
			return false;
		}
		OutNames[0] = ToUtf8String(Positive);
		OutNames[1] = ToUtf8String(Negative);
		return true;
	}

	// Whether the two sides name another first definition with the type of the one at Place for flow types alone. Each
	// flow type of the legacy compiler is a type of its own: a definition whose type has one is the first with its type,
	// and is not the first with the type of a later one. True if, of each of the two types the sides differ in, the legacy
	// side names what the types of the queries give by that rule: the definition itself if its type has a flow type on the
	// legacy side, else the first definition the queries have the same type of whose type has none there.
	bool IsTypeIdentityOfFlowType(const FSemaFact& Place, const uLang::CUTF8String& LegacyText, const uLang::CUTF8String& QueriesText, const TArray<FFlowTypePlace>& FlowTypePlaces)
	{
		uLang::CUTF8String LegacyNames[2];
		uLang::CUTF8String QueriesNames[2];
		if (!ParseTypeIdentity(LegacyText, LegacyNames) || !ParseTypeIdentity(QueriesText, QueriesNames))
		{
			return false;
		}
		const FTypedDataDefinition* Here = TypedDataDefinitions.FindByPredicate([&Place](const FTypedDataDefinition& Other) { return IsSamePlace(Other.Place, Place); });
		if (Here == nullptr)
		{
			return false;
		}
		for (int32 Polarity = 0; Polarity < 2; ++Polarity)
		{
			if (LegacyNames[Polarity] == QueriesNames[Polarity])
			{
				continue;
			}
			const bool bNegative = Polarity == 1;
			const TQueryHandle<FType>& Type = bNegative ? Here->NegativeType : Here->PositiveType;
			const auto HasFlowTypeAt = [&FlowTypePlaces, bNegative](const FTypedDataDefinition& Definition)
			{
				return FlowTypePlaces.ContainsByPredicate([&Definition, bNegative](const FFlowTypePlace& Flow)
				{
					return IsSamePlace(Flow.Place, Definition.Place) && (bNegative ? Flow.bNegativeType : Flow.bPositiveType);
				});
			};

			// The first in fact order
			const FTypedDataDefinition* First = HasFlowTypeAt(*Here) ? Here : TypedDataDefinitions.FindByPredicate([&Type, &HasFlowTypeAt, bNegative](const FTypedDataDefinition& Other)
			{
				return (bNegative ? Other.NegativeType : Other.PositiveType) == Type && !HasFlowTypeAt(Other);
			});
			if (First == nullptr || First->QualifiedName != LegacyNames[Polarity])
			{
				return false;
			}
		}
		return true;
	}

	// Whether the two sides print the signature of a function differently for a type of types alone, whose two types the
	// legacy compiler made of flow types and prints both: the text of the legacy side is that of the queries once each
	// "type(T, T)" in it is its T. The structure of the signature, which is a fact of its own, is to be the same.
	static bool IsTypeOfTypesOfTwoTypes(const FSemaFact& LegacyFact, const FSemaFact& QueriesFact)
	{
		const auto IsSignature = [](const uLang::CUTF8String& Text)
		{
			return FCStringAnsi::Strncmp(Text.AsCString(), "signature ", 10) == 0 && FCStringAnsi::Strncmp(Text.AsCString(), "signature structure ", 20) != 0;
		};
		return IsSignature(LegacyFact.Text) && IsSignature(QueriesFact.Text) && LegacyFact.Text != QueriesFact.Text
			&& CollapseEqualTypeTypes(LegacyFact.Text) == QueriesFact.Text;
	}

	// The dump of the positive type of the `type structure` fact of Facts at Place, of the negative type if bNegative. Empty
	// where there is no such fact.
	static FString GetTypeStructure(const TArray<FSemaFact>& Facts, const FSemaFact& Place, bool bNegative)
	{
		for (const FSemaFact& Fact : Facts)
		{
			if (!IsSamePlace(Fact, Place))
			{
				continue;
			}
			FString Text(UTF8_TO_TCHAR(Fact.Text.AsCString()));
			FString Positive;
			FString Negative;
			if (Text.RemoveFromStart(TEXT("type structure "), ESearchCase::CaseSensitive) && Text.Split(TEXT("  negative "), &Positive, &Negative, ESearchCase::CaseSensitive))
			{
				return bNegative ? Negative : Positive;
			}
		}
		return FString();
	}

	// Whether the two sides name another first definition with the type of the one at Place because that type has an instance
	// of a parametric type. The legacy compiler makes a type of its own of each instance that is written
	// (CSemanticProgram::CreateInstantiatedClass), which is the one class of the instance once it is normalized: a definition
	// whose type has one is the first with its type. The definition the queries name has, on the legacy side, a type of the
	// same structure as the one at Place.
	bool IsTypeIdentityOfInstance(const FSemaFact& Place, const uLang::CUTF8String& LegacyText, const uLang::CUTF8String& QueriesText, const TArray<FSemaFact>& LegacyFacts)
	{
		uLang::CUTF8String LegacyNames[2];
		uLang::CUTF8String QueriesNames[2];
		if (!ParseTypeIdentity(LegacyText, LegacyNames) || !ParseTypeIdentity(QueriesText, QueriesNames))
		{
			return false;
		}
		const FTypedDataDefinition* Here = TypedDataDefinitions.FindByPredicate([&Place](const FTypedDataDefinition& Other) { return IsSamePlace(Other.Place, Place); });
		if (Here == nullptr)
		{
			return false;
		}
		for (int32 Polarity = 0; Polarity < 2; ++Polarity)
		{
			if (LegacyNames[Polarity] == QueriesNames[Polarity])
			{
				continue;
			}

			// An instance is dumped with its arguments, `[t := ..]`
			const FString Structure(UTF8_TO_TCHAR(DumpType(Polarity == 1 ? Here->NegativeType : Here->PositiveType).AsCString()));
			if (LegacyNames[Polarity] != Here->QualifiedName || !Structure.Contains(TEXT(" := "), ESearchCase::CaseSensitive))
			{
				return false;
			}

			const FTypedDataDefinition* Named = TypedDataDefinitions.FindByPredicate([&QueriesNames, Polarity](const FTypedDataDefinition& Other) { return Other.QualifiedName == QueriesNames[Polarity]; });
			const FString LegacyStructure = GetTypeStructure(LegacyFacts, Place, Polarity == 1);
			if (Named == nullptr || LegacyStructure.IsEmpty() || LegacyStructure != GetTypeStructure(LegacyFacts, Named->Place, Polarity == 1))
			{
				return false;
			}
		}
		return true;
	}

	// Whether the two sides differ in the return type of the negative type of the signature of a union's function with no
	// parameter alone, where the queries have `any` and the legacy compiler a flow type. With no type variable no use of
	// the function makes an instance (Instantiate), and a union is not made where its function is used: what each use in
	// the project requires flows into that one flow type.
	static bool IsFlowedNegativeReturnTypeOfUnion(const FSemaFact& LegacyFact, const FSemaFact& QueriesFact, const TArray<FSemaFact>& NegativeFlowSignaturePlaces, const TArray<FSemaFact>& QueriesFacts)
	{
		const auto IsAt = [&LegacyFact](const FSemaFact& Place) { return IsSamePlace(Place, LegacyFact); };
		const bool bUnion = QueriesFacts.ContainsByPredicate([&IsAt](const FSemaFact& Fact)
		{
			return IsAt(Fact) && FCStringAnsi::Strncmp(Fact.Text.AsCString(), "signature structure Function(Tuple(), Type(Union(", 49) == 0;
		});
		return bUnion && IsFlowedNegativeReturnTypeOfNoParameter(LegacyFact, QueriesFact, NegativeFlowSignaturePlaces);
	}

	// Whether the two sides differ in the return type of the negative type of the signature of a function with no return
	// type and no parameter alone, where the queries have `any` and the legacy compiler a flow type. With no type variable
	// no use of the function makes an instance (Instantiate): what each use in the project requires flows into that one
	// flow type.
	static bool IsFlowedNegativeReturnTypeOfNoParameter(const FSemaFact& LegacyFact, const FSemaFact& QueriesFact, const TArray<FSemaFact>& NegativeFlowSignaturePlaces)
	{
		if (!NegativeFlowSignaturePlaces.ContainsByPredicate([&LegacyFact](const FSemaFact& Place) { return IsSamePlace(Place, LegacyFact); }))
		{
			return false;
		}
		const FString Legacy(UTF8_TO_TCHAR(LegacyFact.Text.AsCString()));
		const FString Queries(UTF8_TO_TCHAR(QueriesFact.Text.AsCString()));
		const bool bStructure = Queries.StartsWith(TEXT("signature structure "), ESearchCase::CaseSensitive);
		const TCHAR* Negative = bStructure ? TEXT("  negative Function(Tuple(), ") : TEXT("  negative type{_()<converges>:");
		const int32 NegativeIndex = Queries.Find(Negative, ESearchCase::CaseSensitive);
		if (!Queries.StartsWith(TEXT("signature "), ESearchCase::CaseSensitive) || NegativeIndex == INDEX_NONE)
		{
			return false;
		}
		const int32 ReturnTypeIndex = NegativeIndex + FCString::Strlen(Negative);
		const FString After = Queries.Mid(ReturnTypeIndex);
		return FCString::Strncmp(*Legacy, *Queries, ReturnTypeIndex) == 0 && Legacy.Len() > ReturnTypeIndex
			&& (bStructure ? After.StartsWith(TEXT("Any, {"), ESearchCase::CaseSensitive) && Legacy.EndsWith(After.Mid(3), ESearchCase::CaseSensitive) : After.Equals(TEXT("any}"), ESearchCase::CaseSensitive));
	}

	// Whether the two sides differ in `castable` of what the signature of a function with no parameter returns alone, where
	// its class has a super class and the queries have it. The legacy compiler asks it where the function is first used,
	// and a class is not castable to it until the inheritance of each class up its super class chain is made
	// (CClass::IsCastable): by the order of its work.
	static bool IsCastableBeforeSuperClass(const FSemaFact& LegacyFact, const FSemaFact& QueriesFact, const TArray<FSemaFact>& QueriesFacts)
	{
		const FString Legacy(UTF8_TO_TCHAR(LegacyFact.Text.AsCString()));
		const FString Queries(UTF8_TO_TCHAR(QueriesFact.Text.AsCString()));
		const TCHAR* Start = TEXT("signature structure Function(Tuple(), Type(Class(");
		const TCHAR* Castable = TEXT(", castable), {");
		const int32 CastableIndex = Queries.Find(Castable, ESearchCase::CaseSensitive);
		if (!Legacy.StartsWith(Start, ESearchCase::CaseSensitive) || !Queries.StartsWith(Start, ESearchCase::CaseSensitive) || CastableIndex == INDEX_NONE
			|| Legacy != Queries.Left(CastableIndex) + TEXT("), {") + Queries.Mid(CastableIndex + FCString::Strlen(Castable)))
		{
			return false;
		}
		return QueriesFacts.ContainsByPredicate([&LegacyFact](const FSemaFact& Fact)
		{
			return IsSamePlace(Fact, LegacyFact) && FCStringAnsi::Strncmp(Fact.Text.AsCString(), "super  class ", 13) == 0;
		});
	}

	// Whether the two sides differ in the return type of the negative type of a signature alone, at a parametric type whose
	// class or union leads back to it, where the queries have `type` and the legacy compiler a flow type: a call of the
	// function in its own class is of that flow type, with no instance made, and what the body of a method does with a
	// value of it has flowed into it.
	bool IsFlowedNegativeReturnType(const FSemaFact& LegacyFact, const FSemaFact& QueriesFact, const TArray<FSemaFact>& NegativeFlowSignaturePlaces) const
	{
		const auto IsAt = [&LegacyFact](const FSemaFact& Place) { return IsSamePlace(Place, LegacyFact); };
		if (!BodyRingSignaturePlaces.ContainsByPredicate(IsAt) || !NegativeFlowSignaturePlaces.ContainsByPredicate(IsAt))
		{
			return false;
		}
		const FString Legacy(UTF8_TO_TCHAR(LegacyFact.Text.AsCString()));
		const FString Queries(UTF8_TO_TCHAR(QueriesFact.Text.AsCString()));
		const int32 Negative = Queries.Find(TEXT("  negative "), ESearchCase::CaseSensitive);
		if (!Legacy.StartsWith(TEXT("signature "), ESearchCase::CaseSensitive) || !Queries.StartsWith(TEXT("signature "), ESearchCase::CaseSensitive) || Negative == INDEX_NONE)
		{
			return false;
		}

		// The side of the queries is what the two start with, the return type, and what the two end with: of the structure
		// the effects and the type variables, of the type as code the brace of `type{..}`
		const bool bStructure = Queries.StartsWith(TEXT("signature structure "), ESearchCase::CaseSensitive);
		const TCHAR* ReturnType = bStructure ? TEXT("Type(False, Any)") : TEXT("type");
		const int32 ReturnTypeLen = FCString::Strlen(ReturnType);
		for (int32 Start = Queries.Find(ReturnType, ESearchCase::CaseSensitive, ESearchDir::FromStart, Negative); Start != INDEX_NONE;
			Start = Queries.Find(ReturnType, ESearchCase::CaseSensitive, ESearchDir::FromStart, Start + 1))
		{
			const FString After = Queries.Mid(Start + ReturnTypeLen);
			if (IsIdentifierChar(Queries[Start - 1]) || !(bStructure ? After.StartsWith(TEXT(", {"), ESearchCase::CaseSensitive) : After.Equals(TEXT("}"), ESearchCase::CaseSensitive)))
			{
				continue;
			}
			if (Start + After.Len() <= Legacy.Len() && FCString::Strncmp(*Legacy, *Queries, Start) == 0 && Legacy.EndsWith(After, ESearchCase::CaseSensitive))
			{
				return true;
			}
		}
		return false;
	}

	// `sema` of one package, then each fact of its data definitions and of the built-in definitions of its modules
	// next to the Legacy compiler's of the last `legacybuild`, then the relations between the types of its adjacent definitions,
	// each line of its identifier dump next to Legacy's, and each line of its digest next to Legacy's
	void SemaCompare(const FString& PackageName)
	{
		if (!LegacyBuild.HasProgram())
		{
			UE_LOGF(LogVerseTestIncremental, Display, "Nothing has been built by the Legacy compiler yet. Use `legacybuild` first.");
			return;
		}

		TArray<FSemaFact> LegacyFacts;
		if (!LegacyBuild.ListFacts(ToUtf8String(PackageName), LegacyFacts))
		{
			UE_LOGF(LogVerseTestIncremental, Display, "Usage: semacompare <package>, where package is one of:");
			for (const uLang::CUTF8String& Name : LegacyBuild.GetPackageNames())
			{
				UE_LOGF(LogVerseTestIncremental, Display, "  %s", Name.AsCString());
			}
			return;
		}

		Sema(PackageName, true);
		AddTypeIdentityFacts();

		UE_LOGF(LogVerseTestIncremental, Display, "  Data definitions and built-in definitions, compared with the Legacy compiler:");
		if (FileSystem->HasOverlay())
		{
			UE_LOGF(LogVerseTestIncremental, Display, "  An overlay is set, which the Legacy compiler does not see: the two sides are not of the same source.");
		}

		// The queries have no flow type: a type that the legacy compiler has one for is its child
		TArray<uLang::CUTF8String> FlowTypeFacts;
		TArray<FFlowTypePlace> FlowTypePlaces;
		TArray<FSemaFact> NegativeFlowSignaturePlaces;
		for (FSemaFact& Fact : LegacyFacts)
		{
			if (Fact.bFlowNegativeReturnType)
			{
				NegativeFlowSignaturePlaces.Add(Fact);
			}
			if (FCStringAnsi::Strstr(Fact.Text.AsCString(), "Flow(positive, ") != nullptr || FCStringAnsi::Strstr(Fact.Text.AsCString(), "Flow(negative, ") != nullptr)
			{
				FlowTypePlaces.Add(MakeFlowTypePlace(Fact));
				Fact.Text = RemoveFlowTypes(Fact.Text);
				FlowTypeFacts.Add(Fact.Text);
			}
		}
		LegacyFacts.Sort(&IsFactBefore);
		SemaFacts.Sort(&IsFactBefore);

		const uLang::CUTF8String* Path = nullptr;
		const auto PrintFact = [&Path](const char* Side, const FSemaFact& Fact)
		{
			if (Path == nullptr || *Path != Fact.Path)
			{
				Path = &Fact.Path;
				UE_LOGF(LogVerseTestIncremental, Display, "    %s", Fact.Path.AsCString());
			}
			UE_LOGF(LogVerseTestIncremental, Display, "      %-12s  %d:%d  %s", Side, Fact.Row, Fact.Column, Fact.Text.AsCString());
		};

		// The facts of one side alone that pair, at one place, as a difference that is expected of flow types: why, else null
		TArray<const char*> LegacyExpected;
		TArray<const char*> QueriesExpected;
		LegacyExpected.SetNumZeroed(LegacyFacts.Num());
		QueriesExpected.SetNumZeroed(SemaFacts.Num());

		// The signatures whose facts differ by the return type of the negative type of a function of a ring of bodies alone
		TArray<FSemaFact> FlowedReturnTypePlaces;
		TArray<FSemaFact> NoParameterReturnTypePlaces;
		{
			TArray<int32> LegacyOnly;
			TArray<int32> QueriesOnly;
			int32 LegacyIndex = 0;
			int32 SemaIndex = 0;
			while (LegacyIndex < LegacyFacts.Num() || SemaIndex < SemaFacts.Num())
			{
				const bool bHasLegacy = LegacyIndex < LegacyFacts.Num();
				const bool bHasQueries = SemaIndex < SemaFacts.Num();
				if (bHasLegacy && (!bHasQueries || IsFactBefore(LegacyFacts[LegacyIndex], SemaFacts[SemaIndex])))
				{
					LegacyOnly.Add(LegacyIndex++);
				}
				else if (bHasQueries && (!bHasLegacy || IsFactBefore(SemaFacts[SemaIndex], LegacyFacts[LegacyIndex])))
				{
					QueriesOnly.Add(SemaIndex++);
				}
				else
				{
					++LegacyIndex;
					++SemaIndex;
				}
			}
			// Whether the fact itself had a flow type, not another of the same text
			const auto HadFlowType = [&FlowTypePlaces](const FSemaFact& Fact)
			{
				return FlowTypePlaces.ContainsByPredicate([&Fact](const FFlowTypePlace& Flow) { return IsSamePlace(Flow.Place, Fact) && RemoveFlowTypes(Flow.Place.Text) == Fact.Text; });
			};
			const auto IsSameSignatureStructure = [&LegacyFacts, &LegacyOnly](const FSemaFact& Place)
			{
				return !LegacyOnly.ContainsByPredicate([&LegacyFacts, &Place](const int32 Index)
				{
					return IsSamePlace(LegacyFacts[Index], Place) && FCStringAnsi::Strncmp(LegacyFacts[Index].Text.AsCString(), "signature structure ", 20) == 0;
				});
			};
			for (const int32 LegacyOnlyIndex : LegacyOnly)
			{
				const FSemaFact& LegacyFact = LegacyFacts[LegacyOnlyIndex];
				for (const int32 QueriesOnlyIndex : QueriesOnly)
				{
					const FSemaFact& QueriesFact = SemaFacts[QueriesOnlyIndex];
					if (QueriesExpected[QueriesOnlyIndex] != nullptr || !IsSamePlace(LegacyFact, QueriesFact))
					{
						continue;
					}
					static const char FlowedNegativeReturnType[] = "negative return type of a parametric type called in its own class";
					static const char NoParameterNegativeReturnType[] = "negative return type of a function with no return type and no parameter";
					const char* Reason = IsTypeIdentityOfFlowType(LegacyFact, LegacyFact.Text, QueriesFact.Text, FlowTypePlaces) ? "type identity of a flow type"
						: IsTypeIdentityOfInstance(LegacyFact, LegacyFact.Text, QueriesFact.Text, LegacyFacts) ? "type identity of an instance of a parametric type"
						: (IsSameSignatureStructure(LegacyFact) && IsTypeOfTypesOfTwoTypes(LegacyFact, QueriesFact)) ? "`type(T, T)` of a signature"
						: IsFlowedNegativeReturnType(LegacyFact, QueriesFact, NegativeFlowSignaturePlaces) ? FlowedNegativeReturnType
						: IsFlowedNegativeReturnTypeOfUnion(LegacyFact, QueriesFact, NegativeFlowSignaturePlaces, SemaFacts) ? "negative return type of a union with no parameter"
						: IsFlowedNegativeReturnTypeOfNoParameter(LegacyFact, QueriesFact, NegativeFlowSignaturePlaces) ? NoParameterNegativeReturnType
						: IsCastableBeforeSuperClass(LegacyFact, QueriesFact, SemaFacts) ? "`castable` of a class used before its super class is made"
						: (HadFlowType(LegacyFact) && IsSameButForWeakMapAliases(LegacyFact.Text, QueriesFact.Text, TArray<FString>())) ? "alias in the weak map of a module `var`" : nullptr;
					if (Reason != nullptr)
					{
						LegacyExpected[LegacyOnlyIndex] = Reason;
						QueriesExpected[QueriesOnlyIndex] = Reason;
						if (Reason == FlowedNegativeReturnType)
						{
							FlowedReturnTypePlaces.Add(LegacyFact);
						}
						else if (Reason == NoParameterNegativeReturnType)
						{
							NoParameterReturnTypePlaces.Add(LegacyFact);
						}
						break;
					}
				}
			}
		}

		// The identifier dump of the legacy side, which is tallied apart from the other facts
		TArray<FLegacySnippetIdentifiers> LegacySnippets;
		LegacyBuild.ListIdentifiers(ToUtf8String(PackageName), LegacySnippets);
		TArray<FPlacedIdentifier> LegacyIdentifiers;
		for (const FLegacySnippetIdentifiers& Snippet : LegacySnippets)
		{
			for (const FIdentifierLine& Line : Snippet.Lines)
			{
				LegacyIdentifiers.Add(FPlacedIdentifier{Snippet.Path, Line});
			}
		}

		int32 NumSame = 0;
		int32 NumSameButFlowType = 0;
		int32 NumQueriesOnly = 0;
		int32 NumQueriesOnlyGlitches = 0;
		FIdentifierTotals ExpectedFacts;
		int32 LegacyIndex = 0;
		int32 SemaIndex = 0;
		while (LegacyIndex < LegacyFacts.Num() || SemaIndex < SemaFacts.Num())
		{
			const bool bHasLegacy = LegacyIndex < LegacyFacts.Num();
			const bool bHasQueries = SemaIndex < SemaFacts.Num();
			if (bHasLegacy && (!bHasQueries || IsFactBefore(LegacyFacts[LegacyIndex], SemaFacts[SemaIndex])))
			{
				if (LegacyExpected[LegacyIndex] != nullptr)
				{
					// Counted once, of the two facts
					ExpectedFacts.AddExpected(uLang::CUTF8String(LegacyExpected[LegacyIndex]));
				}
				PrintFact(LegacyExpected[LegacyIndex] != nullptr ? "expected" : "legacy only", LegacyFacts[LegacyIndex]);
				++LegacyIndex;
			}
			else if (bHasQueries && (!bHasLegacy || IsFactBefore(SemaFacts[SemaIndex], LegacyFacts[LegacyIndex])))
			{
				// The one glitch of the queries alone that is expected: counted, a fact of the queries' side only
				const bool bBeforeLocal = QueriesExpected[SemaIndex] == nullptr && IsAmbiguityBeforeLocal(SemaFacts[SemaIndex], LegacyFacts, LegacyIdentifiers, SemaIdentifiers);
				if (bBeforeLocal)
				{
					ExpectedFacts.AddExpected("ambiguity of a use before a later local");
				}
				const bool bExpected = QueriesExpected[SemaIndex] != nullptr || bBeforeLocal;
				PrintFact(bExpected ? "expected" : "queries only", SemaFacts[SemaIndex]);
				NumQueriesOnly += bExpected ? 0 : 1;
				NumQueriesOnlyGlitches += !bBeforeLocal && IsGlitchOfQueriesAlone(SemaFacts[SemaIndex], LegacyFacts) ? 1 : 0;
				++SemaIndex;
			}
			else
			{
				PrintFact("same", LegacyFacts[LegacyIndex]);
				++NumSame;
				// The fact that had the flow type, not another of the same text
				const FSemaFact& Same = LegacyFacts[LegacyIndex];
				NumSameButFlowType += FlowTypePlaces.ContainsByPredicate([&Same](const FFlowTypePlace& Flow) { return IsSamePlace(Flow.Place, Same) && RemoveFlowTypes(Flow.Place.Text) == Same.Text; }) ? 1 : 0;
				++LegacyIndex;
				++SemaIndex;
			}
		}

		// The relations between types, which are tallied apart from the other facts
		TArray<FTypeRelationFact> LegacyRelations;
		LegacyBuild.ListTypeRelations(ToUtf8String(PackageName), LegacyRelations);
		UE_LOGF(LogVerseTestIncremental, Display, "  Relations between types, compared with the Legacy compiler:");
		FIdentifierTotals Relations;
		CompareTypeRelations(LegacyRelations, SemaRelations, FlowedReturnTypePlaces, NoParameterReturnTypePlaces, Relations);

		UE_LOGF(LogVerseTestIncremental, Display, "  Identifiers, compared with the Legacy compiler:");
		Path = nullptr;
		FIdentifierTotals Identifiers;
		FIdentifierTotals Expressions;
		TArray<FGlitchPlace> LegacyGlitches;
		for (const FSemaFact& Fact : LegacyFacts)
		{
			// "glitch 3502 to 4:8  <message>"
			const char* End = FCStringAnsi::Strncmp(Fact.Text.AsCString(), "glitch ", 7) == 0 ? FCStringAnsi::Strstr(Fact.Text.AsCString(), " to ") : nullptr;
			if (End != nullptr)
			{
				FGlitchPlace& Glitch = LegacyGlitches.AddDefaulted_GetRef();
				Glitch.Path = Fact.Path;
				Glitch.Row = Fact.Row;
				Glitch.Column = Fact.Column;
				char* Colon = nullptr;
				Glitch.EndRow = FCStringAnsi::Strtoi(End + 4, &Colon, 10);
				Glitch.EndColumn = Colon != nullptr && *Colon == ':' ? FCStringAnsi::Atoi(Colon + 1) : 0;
			}
		}
		CompareIdentifiers(LegacyIdentifiers, SemaIdentifiers, LegacyGlitches, Identifiers, Expressions,
			[&Path](const char* Outcome, const FPlacedIdentifier& Identifier, const uLang::CUTF8String& LegacyResolution, const uLang::CUTF8String& QueriesResolution)
		{
			if (Path == nullptr || *Path != Identifier.Path)
			{
				Path = &Identifier.Path;
				UE_LOGF(LogVerseTestIncremental, Display, "    %s", Identifier.Path.AsCString());
			}
			UE_LOGF(LogVerseTestIncremental, Display, "      %-12s  %d:%d  %s", Outcome, Identifier.Line.Row, Identifier.Line.Column, DescribeIdentifier(Identifier, LegacyResolution, QueriesResolution).AsCString());
		});

		// The digest, which is tallied apart from the other facts. Last of what is asked of Legacy: its generator changes the program.
		uLang::CUTF8String LegacyDigest;
		TArray<FGlitchRecord> DigestGlitches;
		const bool bHasLegacyDigest = LegacyBuild.PrintDigest(ToUtf8String(PackageName), LegacyDigest, DigestGlitches);
		FIdentifierTotals Digest;
		if (bHasLegacyDigest)
		{
			UE_LOGF(LogVerseTestIncremental, Display, "  Digest, compared with the Legacy compiler:");
			CompareDigests(LegacyDigest, SemaDigest, Digest);
			for (const FGlitchRecord& Glitch : DigestGlitches)
			{
				UE_LOGF(LogVerseTestIncremental, Display, "      digest glitch: %s", MakeGlitchFact(Glitch).Text.AsCString());
			}
		}

		// "12 of 14 Legacy facts are the same, 0 are only from the queries, 3 same but for a flow type of Legacy, 2 expected
		// (type identity of a flow type 2)": an expected one is a fact of each side, and is not among the same. Where there is
		// one, ", 1 glitches that Legacy does not report" after those only from the queries.
		uLang::CUTF8StringBuilder FactsText;
		FactsText.AppendFormat("%d of %d Legacy facts are the same, %d are only from the queries", NumSame, LegacyFacts.Num(), NumQueriesOnly);
		if (NumQueriesOnlyGlitches > 0)
		{
			FactsText.AppendFormat(", %d glitches that Legacy does not report", NumQueriesOnlyGlitches);
		}
		if (NumSameButFlowType > 0)
		{
			FactsText.AppendFormat(", %d same but for a flow type of Legacy", NumSameButFlowType);
		}
		if (ExpectedFacts.NumExpected > 0)
		{
			FactsText.AppendFormat(", %d expected", ExpectedFacts.NumExpected);
			FIdentifierTotals::AppendReasons(FactsText, ExpectedFacts.Expected);
		}
		UE_LOGF(LogVerseTestIncremental, Display, "  %s", FactsText.MoveToString().AsCString());
		UE_LOGF(LogVerseTestIncremental, Display, "  relations: %s", Relations.ToText(true, true).AsCString());
		UE_LOGF(LogVerseTestIncremental, Display, "  idents: %s", Identifiers.ToText(true).AsCString());
		UE_LOGF(LogVerseTestIncremental, Display, "  exprs: %s", Expressions.ToText(true, false, true).AsCString());
		if (bHasLegacyDigest)
		{
			UE_LOGF(LogVerseTestIncremental, Display, "  digest: %s", Digest.ToText(false).AsCString());
		}
		else
		{
			UE_LOGF(LogVerseTestIncremental, Display, "  digest: not compared, the Legacy build has errors");
		}

		// A line of a tally that is no answer of both sides fails the run, as does a glitch the queries alone report
		for (const FIdentifierTotals* Totals : {&Relations, &Identifiers, &Expressions, &Digest})
		{
			bSemaCompareFailed |= Totals->NumDifferent != 0 || Totals->NumLegacyOnly != 0 || Totals->NumQueriesOnly != 0;
		}
		bSemaCompareFailed |= NumQueriesOnlyGlitches != 0;
	}

	// What the definition is, as a line of a lookup shows it
	static uLang::CUTF8String DescribeDefinition(const TQueryHandle<FDefinition>& Handle)
	{
		const FDefinition& Definition = *Handle.Get();
		if (IsBuiltIn(Definition))
		{
			return uLang::CUTF8String("%s  built-in %s", GetQualifiedName(Definition).AsCString(), ToString(Definition.BuiltIn.Get()->Kind));
		}
		if (IsModule(Definition))
		{
			return uLang::CUTF8String("module %s", Definition.Module.Get()->Path.AsCString());
		}
		return uLang::CUTF8String("%s  %s", GetQualifiedName(Definition).AsCString(), ToString(Definition.Kind));
	}

	// One line per definition the name has from the scope, each with the content hash of the lookup
	void PrintLookup(const TQueryHandle<FScope>& ScopeHandle, const uLang::CUTF8String& Name)
	{
		const EIdentifierLookupKind LookupKind = GetScopeLookupKind(ScopeHandle);
		if (LookupKind != EIdentifierLookupKind::Scope)
		{
			// As LookupName
			UE_LOGF(LogVerseTestIncremental, Display, "      lookup %s: not handled: %s", Name.AsCString(), ToString(GetNotHandled(LookupKind)));
			return;
		}

		// For the scope's package, as a use in the scope
		const TQueryHandle<FResolvedDefinitions> LookupHandle = QuerySession.RequestQuery(&ResolveDefinitionQuery, ScopeHandle, Name, FQualifier(), ScopeHandle.Get()->Package);
		const FString Hash = LexToString(LookupHandle.GetContentHash()).Left(8);

		// Copied: a request can run queries
		const TArray<TQueryHandle<FDefinition>> Definitions = LookupHandle.Get()->Definitions.ToArray();
		if (Definitions.IsEmpty())
		{
			UE_LOGF(LogVerseTestIncremental, Display, "      %ls  lookup %s: nothing", *Hash, Name.AsCString());
		}
		for (const TQueryHandle<FDefinition>& Definition : Definitions)
		{
			UE_LOGF(LogVerseTestIncremental, Display, "      %ls  lookup %s: %s", *Hash, Name.AsCString(), DescribeDefinition(Definition).AsCString());
		}
	}

	// One line for the definition the name means from the scope, with the content hash of the resolve
	void PrintResolved(const TQueryHandle<FScope>& ScopeHandle, const uLang::CUTF8String& Name)
	{
		const EIdentifierLookupKind LookupKind = GetScopeLookupKind(ScopeHandle);
		if (LookupKind != EIdentifierLookupKind::Scope)
		{
			// As LookupName
			UE_LOGF(LogVerseTestIncremental, Display, "      resolve %s: not handled: %s", Name.AsCString(), ToString(GetNotHandled(LookupKind)));
			return;
		}

		const TQueryHandle<FResolvedIdentifier> ResolvedHandle = QuerySession.RequestQuery(&ResolveIdentifierQuery, ScopeHandle, Name, FQualifier());
		const FString Hash = LexToString(ResolvedHandle.GetContentHash()).Left(8);

		// Copied: a request can run queries
		const FResolvedIdentifier Resolved = *ResolvedHandle.Get();
		if (Resolved.Kind == EResolvedKind::AccessNotHandled)
		{
			// As LookupName
			UE_LOGF(LogVerseTestIncremental, Display, "      %ls  resolve %s: not handled: %s", *Hash, Name.AsCString(), ToString(GetNotHandled(GetAccessLookupKind(Resolved.AccessNotHandled))));
		}
		else if (Resolved.Kind != EResolvedKind::Definition)
		{
			UE_LOGF(LogVerseTestIncremental, Display, "      %ls  resolve %s: %s", *Hash, Name.AsCString(), ToString(Resolved.Kind));
		}
		else
		{
			UE_LOGF(LogVerseTestIncremental, Display, "      %ls  resolve %s: %s", *Hash, Name.AsCString(), DescribeDefinition(Resolved.Definition).AsCString());
		}
	}

	// One line for the type of a data definition, with the content hash of the query, then one for its value domain.
	// Related: where a definition of a module is added for the relations with the next one.
	void PrintDataDefinitionType(const TQueryHandle<FDesugaredProject>& ProjectHandle, const TQueryHandle<FDefinition>& DeclarationHandle, const FSemaFact& Place,
		TArray<FRelatedDefinition>* Related = nullptr)
	{
		const TQueryHandle<FDataDefinitionType> TypeHandle = QuerySession.RequestQuery(&DataDefinitionTypeQuery, ProjectHandle, DeclarationHandle);
		const FString Hash = LexToString(TypeHandle.GetContentHash()).Left(8);

		// Copied: a request can run queries
		const FDataDefinitionType Type = *TypeHandle.Get();
		const uLang::CUTF8String Text = Type.Kind != EDataDefinitionTypeKind::HasType
			? uLang::CUTF8String("type: not handled")
			: uLang::CUTF8String("type %s  negative %s", TypeText(Type.PositiveType).AsCString(), TypeText(Type.NegativeType).AsCString());
		UE_LOGF(LogVerseTestIncremental, Display, "      %ls  %s", *Hash, Text.AsCString());
		AddSemaFact(Place, Text);
		if (Related != nullptr)
		{
			Related->Add(FRelatedDefinition{Place, GetQualifiedName(*DeclarationHandle.Get()), Type.PositiveType, Type.NegativeType});
		}

		if (Type.Kind == EDataDefinitionTypeKind::HasType)
		{
			AddSemaFact(Place, uLang::CUTF8String("type structure %s  negative %s", DumpType(Type.PositiveType).AsCString(), DumpType(Type.NegativeType).AsCString()));

			FTypedDataDefinition& Typed = TypedDataDefinitions.AddDefaulted_GetRef();
			Typed.Place = Place;
			Typed.QualifiedName = GetQualifiedName(*DeclarationHandle.Get());
			Typed.PositiveType = Type.PositiveType;
			Typed.NegativeType = Type.NegativeType;
		}

		if (!Type.ValueDomain.IsNullOrEmpty())
		{
			const VerseInc::CExprDefinition& Definition = static_cast<const VerseInc::CExprDefinition&>(*DeclarationHandle.Get()->Node.Get());
			PrintTypeExpression(Type.ValueDomain, *Definition.ValueDomain().Get(), Place);
		}
	}

	// One line for the signature of a function, with the content hash of the query, then one per parameter.
	// Related: as PrintDataDefinitionType.
	void PrintFunctionSignature(const TQueryHandle<FDesugaredProject>& ProjectHandle, const TQueryHandle<FDefinition>& DeclarationHandle, const FSemaFact& Place,
		TArray<FRelatedDefinition>* Related = nullptr)
	{
		const TQueryHandle<FFunctionSignature> SignatureHandle = QuerySession.RequestQuery(&FunctionSignatureQuery, ProjectHandle, DeclarationHandle);
		const FString Hash = LexToString(SignatureHandle.GetContentHash()).Left(8);

		// Copied: a request can run queries
		const FFunctionSignature Signature = *SignatureHandle.Get();
		if (Related != nullptr)
		{
			const VerseInc::CExprDefinition& Definition = static_cast<const VerseInc::CExprDefinition&>(*DeclarationHandle.Get()->Node.Get());
			Related->Add(FRelatedDefinition{Place, GetQualifiedName(*DeclarationHandle.Get()), Signature.PositiveType, Signature.NegativeType, !Definition.ValueDomain()});
		}
		if (Signature.Kind != EFunctionSignatureKind::HasSignature)
		{
			// With the guard that declined it, where one did
			const uLang::CUTF8String Text(Signature.Kind == EFunctionSignatureKind::UsedInBody ? "signature: not handled: used in its own body" : "signature: not handled");
			UE_LOGF(LogVerseTestIncremental, Display, "      %ls  %s", *Hash, Text.AsCString());
			AddSemaFact(Place, Text);
			return;
		}

		if (Signature.bParametricTypeScope && !QuerySession.RequestQuery(&TypeDependenciesQuery, ProjectHandle, DeclarationHandle).Get()->BodiesOfRing.IsEmpty())
		{
			BodyRingSignaturePlaces.Add(Place);
			if (Related != nullptr)
			{
				Related->Last().bBodyRingSignature = true;
			}
		}

		const uLang::CUTF8String Text("signature %s  negative %s", TypeText(Signature.PositiveType).AsCString(), TypeText(Signature.NegativeType).AsCString());
		UE_LOGF(LogVerseTestIncremental, Display, "      %ls  %s", *Hash, Text.AsCString());
		AddSemaFact(Place, Text);
		AddSemaFact(Place, uLang::CUTF8String("signature structure %s  negative %s", DumpType(Signature.PositiveType).AsCString(), DumpType(Signature.NegativeType).AsCString()));

		for (const FFunctionParam& Param : Signature.Params)
		{
			uLang::CUTF8StringBuilder ParamText;
			ParamText.AppendFormat("param %s  type structure %s  negative %s", Param.Name.AsCString(), DumpType(Param.PositiveType).AsCString(), DumpType(Param.NegativeType).AsCString());
			ParamText.Append(Param.bNamed ? "  named" : "");
			// As the legacy side: the default is the value of the parameter's definition
			const VerseInc::CExpressionBase* ParamNode = Param.Node.Get();
			ParamText.Append(ParamNode != nullptr && static_cast<const VerseInc::CExprDefinition&>(*ParamNode).Value() ? "  has default" : "");
			if (!Param.ImplicitParam.IsNullOrEmpty())
			{
				ParamText.AppendFormat("  type variable %s", Param.ImplicitParam.Get()->Name.AsCString());
			}
			AddSemaFact(Place, ParamText.MoveToString());
		}

		if (Signature.ExtensionFieldAccessorKind == EExtensionFieldAccessorKind::ExtensionMethod)
		{
			AddSemaFact(Place, "extension method");
		}
		if (Signature.bParametricTypeScope)
		{
			AddSemaFact(Place, "parametric type");
		}
	}

	// One line for each name a class, struct or interface has or inherits: what a lookup from the class's scope finds of it
	// for the class's own package, in order, as CClass::FindDefinitions
	void PrintClassDefinitions(const TQueryHandle<FDesugaredProject>& ProjectHandle, const TQueryHandle<FDefinition>& DeclarationHandle, const FSemaFact& Place)
	{
		// The names of its members and of those of each class it inherits from, of every version. A struct and a function
		// that is no parametric type inherit nothing: no closure is asked of them. Copied: a request can run queries.
		TArray<uLang::CUTF8String> Names;
		FInheritanceClosure Closure;
		if (QuerySession.RequestQuery(&SuperTypesQuery, ProjectHandle, DeclarationHandle).Get()->Kind == ESuperTypesKind::NoClass)
		{
			Closure.OriginalAndInherited.Add(FClassAtVersion{DeclarationHandle, 0});
		}
		else
		{
			Closure = *QuerySession.RequestQuery(&InheritanceClosureQuery, ProjectHandle, DeclarationHandle).Get();
		}
		for (const FClassAtVersion& Entry : Closure.OriginalAndInherited)
		{
			const FTypeMembers TypeMembers = *QuerySession.RequestQuery(&TypeMembersQuery, Entry.Class).Get();
			for (const FTypeMember& Member : TypeMembers.Members)
			{
				if (Member.Definition.Get()->Scope.Get()->Kind == EScopeKind::Class)
				{
					Names.AddUnique(Member.Name);
				}
			}
		}
		if (Names.IsEmpty())
		{
			return;
		}

		const TQueryHandle<FScope> ClassScope = QuerySession.RequestQuery(&ScopeQuery, MakeClassScopeKey(DeclarationHandle));
		const TQueryHandle<FDesugaredPackage> Package = ClassScope.Get()->Package;
		for (const uLang::CUTF8String& Name : Names)
		{
			// Whether the lookup is made, with the override links read: no declaration asks here
			const EIdentifierLookupKind LookupKind = QuerySession.RequestQuery(&FSession::ClassLookupKindTextQuery, ProjectHandle, DeclarationHandle, Name).Get()->Kind;
			if (LookupKind != EIdentifierLookupKind::Scope)
			{
				const FClassDefinitions Every = *QuerySession.RequestQuery(&ClassDefinitionsQuery, ProjectHandle, DeclarationHandle, Name, MAX_uint64).Get();
				const uLang::CUTF8String Text("has %s: not handled: %s", Name.AsCString(), ToString(GetNotHandled(LookupKind)));

				// The log has what the walk comes to where it cannot say which of them the others hide
				uLang::CUTF8StringBuilder Walk;
				const char* Separator = ", of ";
				for (const FClassDefinition& Definition : Every.Definitions)
				{
					Walk.AppendFormat("%s%s", Separator, GetQualifiedName(*Definition.Definition.Get()).AsCString());
					Separator = ", ";
				}
				UE_LOGF(LogVerseTestIncremental, Display, "      %s%s", Text.AsCString(), Every.Kind == EClassDefinitionsKind::Override ? Walk.AsCString() : "");
				AddSemaFact(Place, Text);
				continue;
			}

			const TQueryHandle<FResolvedDefinitions> DefinitionsHandle = QuerySession.RequestQuery(&ScopeDefinitionsQuery, ClassScope, Name, FQualifier(), Package);

			// Copied: a request can run queries
			const TArray<TQueryHandle<FDefinition>> Definitions = DefinitionsHandle.Get()->Definitions.ToArray();
			uLang::CUTF8StringBuilder Text;
			Text.AppendFormat("has %s  ", Name.AsCString());
			const char* Separator = "";
			for (const TQueryHandle<FDefinition>& Definition : Definitions)
			{
				Text.AppendFormat("%s%s", Separator, GetQualifiedName(*Definition.Get()).AsCString());
				Separator = ", ";
			}
			if (Definitions.IsEmpty())
			{
				Text.Append("nothing");
			}
			UE_LOGF(LogVerseTestIncremental, Display, "      %ls  %s", *LexToString(DefinitionsHandle.GetContentHash()).Left(8), Text.AsCString());
			AddSemaFact(Place, Text.MoveToString());
		}
	}

	// "attributes  (/Verse.org/Verse:)native, (/Verse.org/Verse:)public": as the Legacy side of `semacompare` has it
	// (AddAttributesFact). Empty if there is none. The class of an attribute with arguments is that of its expression as
	// the checks of the attributes of the definition had analyzed it.
	uLang::CUTF8String GetAttributesText(const TQueryHandle<FDesugaredProject>& ProjectHandle, const TQueryHandle<FDefinition>& DeclarationHandle, const char* Prefix, const char* Label,
		TConstArrayView<FDefinitionAttribute> Attributes)
	{
		TArray<uLang::CUTF8String> Texts;
		for (const FDefinitionAttribute& Attribute : Attributes)
		{
			TQueryHandle<FDefinition> Class = Attribute.Class;
			if (Attribute.bNotHandled)
			{
				Class = TQueryHandle<FDefinition>();
				if (IsSourceMember(*DeclarationHandle.Get()) && !IsLocal(*DeclarationHandle.Get()))
				{
					const TQueryHandle<FBuiltInTable> TableHandle = QuerySession.RequestQuery(&BuiltInTableQuery);
					const TQueryHandle<FAttributeValidationResult> ValidationHandle = QuerySession.RequestQuery(&DefinitionAttributeGlitchesQuery, ProjectHandle, DeclarationHandle);
					const FAttributeWithArguments* Found = ValidationHandle.Get()->WithArguments.FindByPredicate(
						[&Attribute](const FAttributeWithArguments& Candidate) { return Candidate.Node.Hash == Attribute.Node.Hash; });
					if (Found != nullptr)
					{
						Class = GetAnalyzedAttributeClass(*TableHandle.Get(), *Found->Arguments.Get());
					}
				}
				if (Class.Identity.IsZero())
				{
					return uLang::CUTF8String("%s%s: not handled", Prefix, Label);
				}
			}
			const char* At = Attribute.Type == VerseInc::SAttribute::EType::Attribute ? "@" : "";
			Texts.Add(Attribute.bScoped
				? uLang::CUTF8String("%sscoped{..}", At)
				: uLang::CUTF8String("%s%s%s", At, GetQualifiedName(*Class.Get()).AsCString(), Attribute.bAlias ? " alias" : ""));
		}
		if (Texts.IsEmpty())
		{
			return uLang::CUTF8String();
		}
		Texts.Sort([](const uLang::CUTF8String& Left, const uLang::CUTF8String& Right) { return FCStringAnsi::Strcmp(Left.AsCString(), Right.AsCString()) < 0; });

		uLang::CUTF8StringBuilder Text;
		Text.AppendFormat("%s%s", Prefix, Label);
		const char* Separator = "  ";
		for (const uLang::CUTF8String& AttributeText : Texts)
		{
			Text.AppendFormat("%s%s", Separator, AttributeText.AsCString());
			Separator = ", ";
		}
		return Text.MoveToString();
	}

	// A fact with the content hash of the query it is of. None for an empty text.
	void AddSpecifierFact(const FString& Hash, const FSemaFact& Place, const uLang::CUTF8String& Text)
	{
		if (Text.IsEmpty())
		{
			return;
		}
		UE_LOGF(LogVerseTestIncremental, Display, "      %ls  %d:%d  %s", *Hash, Place.Row, Place.Column, Text.AsCString());
		AddSemaFact(Place, Text);
	}

	// "final", or "final: not handled"
	void AddSpecifierFact(const FString& Hash, const FSemaFact& Place, const char* Prefix, const char* Name, ESpecifier Specifier)
	{
		if (Specifier != ESpecifier::No)
		{
			AddSpecifierFact(Hash, Place, uLang::CUTF8String("%s%s%s", Prefix, Name, Specifier == ESpecifier::Yes ? "" : ": not handled"));
		}
	}

	// One line for the attributes of a definition, one for those of its `var`, and one for each of `final`, `native` and,
	// of a function of a module, `constructor` that it is. Prefix: "member X  " of a member of a class.
	void PrintSpecifiers(const TQueryHandle<FDesugaredProject>& ProjectHandle, const TQueryHandle<FDefinition>& DeclarationHandle, const FSemaFact& Place, const char* Prefix, bool bModuleFunction)
	{
		const TQueryHandle<FDefinitionAttributes> AttributesHandle = QuerySession.RequestQuery(&DefinitionAttributesQuery, ProjectHandle, DeclarationHandle);
		const FString Hash = LexToString(AttributesHandle.GetContentHash()).Left(8);
		const TQueryHandle<FBuiltInTable> TableHandle = QuerySession.RequestQuery(&BuiltInTableQuery);

		// Copied: a request can run queries
		const FDefinitionAttributes Attributes = *AttributesHandle.Get();
		if (Attributes.bNotHandled)
		{
			AddSpecifierFact(Hash, Place, uLang::CUTF8String("%sattributes: not handled", Prefix));
			return;
		}
		AddSpecifierFact(Hash, Place, GetAttributesText(ProjectHandle, DeclarationHandle, Prefix, "attributes", Attributes.Attributes));
		AddSpecifierFact(Hash, Place, GetAttributesText(ProjectHandle, DeclarationHandle, Prefix, "var attributes", Attributes.VarAttributes));

		// What an attribute that is not handled may say, the line of the attributes says
		const FBuiltInTable& Table = *TableHandle.Get();
		if (IsFinal(Table, Attributes) == ESpecifier::Yes)
		{
			AddSpecifierFact(Hash, Place, uLang::CUTF8String("%sfinal", Prefix));
		}
		if (IsNative(Table, Attributes) == ESpecifier::Yes)
		{
			AddSpecifierFact(Hash, Place, uLang::CUTF8String("%snative", Prefix));
		}
		if (bModuleFunction && IsConstructor(Table, Attributes) == ESpecifier::Yes)
		{
			AddSpecifierFact(Hash, Place, uLang::CUTF8String("%sconstructor", Prefix));
		}
	}

	// The payload types and the constructor type of each variant of a union, where the variant is written
	void PrintUnionVariants(const TQueryHandle<FDesugaredProject>& ProjectHandle, const TQueryHandle<FDefinition>& DeclarationHandle, const FSemaFact& Place)
	{
		// Copied: a request can run queries
		const FTypeMembers TypeMembers = *QuerySession.RequestQuery(&TypeMembersQuery, DeclarationHandle).Get();
		for (const FTypeMember& Member : TypeMembers.Members)
		{
			FSemaFact VariantPlace;
			VariantPlace.Path = Place.Path;
			if (const VerseLegacy::Verse::Vst::Node* VstNode = Member.Definition.Get()->Node.Get()->GetMappedVstNode().Get())
			{
				VariantPlace.Row = VstNode->Whence().BeginRow() + 1;
				VariantPlace.Column = VstNode->Whence().BeginColumn() + 1;
			}

			const TQueryHandle<FUnionVariantType> TypeHandle = QuerySession.RequestQuery(&UnionVariantTypeQuery, ProjectHandle, Member.Definition);
			const FString Hash = LexToString(TypeHandle.GetContentHash()).Left(8);
			const FUnionVariantType Type = *TypeHandle.Get();
			if (Type.Kind != EUnionVariantTypeKind::HasType)
			{
				AddSpecifierFact(Hash, VariantPlace, uLang::CUTF8String("variant %s  payload: not handled", Member.Name.AsCString()));
				continue;
			}
			AddSpecifierFact(Hash, VariantPlace, uLang::CUTF8String("variant %s  payload %s  negative %s", Member.Name.AsCString(),
				DumpType(Type.PositivePayloadType).AsCString(), DumpType(Type.NegativePayloadType).AsCString()));
			AddSpecifierFact(Hash, VariantPlace, uLang::CUTF8String("variant %s  constructor %s", Member.Name.AsCString(), DumpType(Type.ConstructorType).AsCString()));
		}
	}

	// What the specifiers of the macro of a class, struct, interface, enumeration or union say of it: one line for its
	// attributes, and one for each property, with the content hash of its query. Of a union, the types of its variants too.
	void PrintTypeSpecifiers(const TQueryHandle<FDesugaredProject>& ProjectHandle, const TQueryHandle<FDefinition>& DeclarationHandle, const FSemaFact& Place)
	{
		const TQueryHandle<FDefinitionAttributes> AttributesHandle = QuerySession.RequestQuery(&DefinitionAttributesQuery, ProjectHandle, DeclarationHandle);
		// Copied: a request can run queries
		const TArray<FDefinitionAttribute> MacroAttributeList = AttributesHandle.Get()->MacroAttributes.ToArray();
		const uLang::CUTF8String MacroAttributes = GetAttributesText(ProjectHandle, DeclarationHandle, "", "macro attributes", MacroAttributeList);

		const TQueryHandle<FEnumSpecifiers> EnumHandle = QuerySession.RequestQuery(&EnumSpecifiersQuery, ProjectHandle, DeclarationHandle);

		// Copied: a request can run queries
		const FEnumSpecifiers Enum = *EnumHandle.Get();
		if (Enum.bEnumeration)
		{
			const FString Hash = LexToString(EnumHandle.GetContentHash()).Left(8);
			AddSpecifierFact(LexToString(AttributesHandle.GetContentHash()).Left(8), Place, MacroAttributes);
			AddSpecifierFact(Hash, Place, Enum.Openness == EEnumOpenness::Open ? "open"
				: Enum.Openness == EEnumOpenness::Closed ? "closed"
				: Enum.Openness == EEnumOpenness::Invalid ? "open and closed" : "openness: not handled");
			AddSpecifierFact(Hash, Place, "", "persistable", Enum.Persistable);
			return;
		}

		const TQueryHandle<FUnionSpecifiers> UnionHandle = QuerySession.RequestQuery(&UnionSpecifiersQuery, ProjectHandle, DeclarationHandle);
		const FUnionSpecifiers Union = *UnionHandle.Get();
		if (Union.bUnion)
		{
			const FString Hash = LexToString(UnionHandle.GetContentHash()).Left(8);
			AddSpecifierFact(LexToString(AttributesHandle.GetContentHash()).Left(8), Place, MacroAttributes);
			AddSpecifierFact(Hash, Place, Union.Openness == EUnionOpenness::Open ? "open"
				: Union.Openness == EUnionOpenness::Closed ? "closed"
				: Union.Openness == EUnionOpenness::Invalid ? "open and closed" : "openness: not handled");
			AddSpecifierFact(Hash, Place, "", "persistable", Union.Persistable);
			PrintUnionVariants(ProjectHandle, DeclarationHandle, Place);
			return;
		}

		const TQueryHandle<FClassSpecifiers> ClassHandle = QuerySession.RequestQuery(&ClassSpecifiersQuery, ProjectHandle, DeclarationHandle);
		const FClassSpecifiers Class = *ClassHandle.Get();
		if (!Class.bClass)
		{
			return;
		}
		const FString Hash = LexToString(ClassHandle.GetContentHash()).Left(8);
		AddSpecifierFact(LexToString(AttributesHandle.GetContentHash()).Left(8), Place, MacroAttributes);

		AddSpecifierFact(Hash, Place, uLang::CUTF8String("constructor %s", GetAccessLevelText(Class.ConstructorAccess).AsCString()));
		AddSpecifierFact(Hash, Place, uLang::CUTF8String("constructor effects %s", DumpEffectSet(Class.ConstructorEffects).AsCString()));

		AddSpecifierFact(Hash, Place, "", "abstract", Class.Abstract);
		AddSpecifierFact(Hash, Place, "", "unique", Class.Unique);
		AddSpecifierFact(Hash, Place, "", "final", Class.Final);
		AddSpecifierFact(Hash, Place, "", "persistable", Class.Persistable);
		AddSpecifierFact(Hash, Place, "", "castable", Class.Castable);

		const TQueryHandle<FClassConcrete> ConcreteHandle = QuerySession.RequestQuery(&ClassConcreteQuery, ProjectHandle, DeclarationHandle);
		const FClassConcrete Concrete = *ConcreteHandle.Get();
		const FString ConcreteHash = LexToString(ConcreteHandle.GetContentHash()).Left(8);
		AddSpecifierFact(ConcreteHash, Place, "", "concrete", Concrete.Concrete);
		AddSpecifierFact(ConcreteHash, Place, "", "marked concrete", Concrete.MarkedConcrete);
	}

	// The type of each data member and the signature of each method of a class, struct or interface, where the member is
	// written: the lines of a data definition and of a function of a module, but its name, access level and specifiers
	void PrintClassMembers(const TQueryHandle<FDesugaredProject>& ProjectHandle, const FTypeMembers& TypeMembers, const FSemaFact& Place)
	{
		for (const FTypeMember& Member : TypeMembers.Members)
		{
			// Copied: a request can run queries
			const TQueryHandle<FDefinition> DefinitionHandle = Member.Definition;
			const EDeclarationKind Kind = DefinitionHandle.Get()->Kind;
			if (Member.bNotHandled || (Kind != EDeclarationKind::Data && Kind != EDeclarationKind::Function))
			{
				continue;
			}

			FSemaFact MemberPlace;
			MemberPlace.Path = Place.Path;
			if (const VerseLegacy::Verse::Vst::Node* VstNode = DefinitionHandle.Get()->Node.Get()->GetMappedVstNode().Get())
			{
				MemberPlace.Row = VstNode->Whence().BeginRow() + 1;
				MemberPlace.Column = VstNode->Whence().BeginColumn() + 1;
			}
			UE_LOGF(LogVerseTestIncremental, Display, "      %d:%d  member %s", MemberPlace.Row, MemberPlace.Column, Member.Name.AsCString());
			AddSemaFact(MemberPlace, uLang::CUTF8String("qualified %s", GetQualifiedName(*DefinitionHandle.Get()).AsCString()));
			if (Kind == EDeclarationKind::Data)
			{
				PrintDataDefinitionType(ProjectHandle, DefinitionHandle, MemberPlace);
				PrintVarAccessLevel(ProjectHandle, DefinitionHandle, MemberPlace);
				PrintHasValue(DefinitionHandle, MemberPlace, "has default");
				PrintDataDefinitionValue(ProjectHandle, DefinitionHandle, MemberPlace);
			}
			else
			{
				PrintFunctionSignature(ProjectHandle, DefinitionHandle, MemberPlace);
				PrintHasValue(DefinitionHandle, MemberPlace, "has body");
			}
		}
	}

	// One line for the members of the scope of a class, struct, interface or enumeration, if it has any, one for the access
	// level of each and those of its specifiers, one for each name a class has or inherits, those of the specifiers of the
	// type's macro, and one for the super types of a class or interface, each with the content hash of its query
	void PrintTypeScope(const TQueryHandle<FDesugaredProject>& ProjectHandle, const TQueryHandle<FDefinition>& DeclarationHandle, const FSemaFact& Place)
	{
		const TQueryHandle<FTypeMembers> MembersHandle = QuerySession.RequestQuery(&TypeMembersQuery, DeclarationHandle);

		// Copied: a request can run queries
		const FTypeMembers TypeMembers = *MembersHandle.Get();
		if (TypeMembers.Members.Num() > 0)
		{
			uLang::CUTF8StringBuilder Members;
			if (TypeMembers.Members.ContainsByPredicate([](const FTypeMember& Member) { return Member.bNotHandled; }))
			{
				Members.Append("members: not handled");
			}
			else
			{
				const char* Separator = "members  ";
				for (const FTypeMember& Member : TypeMembers.Members)
				{
					Members.AppendFormat("%s%s %s", Separator, ToString(Member.Definition.Get()->Kind), Member.Name.AsCString());
					Separator = ", ";
				}
			}
			UE_LOGF(LogVerseTestIncremental, Display, "      %ls  %s", *LexToString(MembersHandle.GetContentHash()).Left(8), Members.AsCString());
			AddSemaFact(Place, Members.MoveToString());
		}

		// The access level of each member, where the member is written
		for (const FTypeMember& Member : TypeMembers.Members)
		{
			if (Member.bNotHandled)
			{
				continue;
			}

			FSemaFact MemberPlace;
			MemberPlace.Path = Place.Path;
			if (const VerseLegacy::Verse::Vst::Node* VstNode = Member.Definition.Get()->Node.Get()->GetMappedVstNode().Get())
			{
				MemberPlace.Row = VstNode->Whence().BeginRow() + 1;
				MemberPlace.Column = VstNode->Whence().BeginColumn() + 1;
			}
			const TQueryHandle<FDefinitionAccessLevel> AccessHandle = QuerySession.RequestQuery(&DefinitionAccessLevelQuery, ProjectHandle, Member.Definition);
			const uLang::CUTF8String Text("member %s  %s", Member.Name.AsCString(), GetAccessLevelText(*AccessHandle.Get()).AsCString());
			UE_LOGF(LogVerseTestIncremental, Display, "      %ls  %d:%d  %s", *LexToString(AccessHandle.GetContentHash()).Left(8), MemberPlace.Row, MemberPlace.Column, Text.AsCString());
			AddSemaFact(MemberPlace, Text);

			PrintSpecifiers(ProjectHandle, Member.Definition, MemberPlace, uLang::CUTF8String("member %s  ", Member.Name.AsCString()).AsCString(), false);

			// What the member overrides: no line of one that overrides nothing
			const TQueryHandle<FMemberOverridesText> OverridesHandle = QuerySession.RequestQuery(&FSession::MemberOverridesTextQuery, ProjectHandle, Member.Definition);
			const FMemberOverridesText Overrides = *OverridesHandle.Get();
			if (Overrides.Kind != EOverrideLinkKind::None)
			{
				const uLang::CUTF8String OverridesText = Overrides.Kind == EOverrideLinkKind::Overrides
					? uLang::CUTF8String("member %s  overrides %s", Member.Name.AsCString(), Overrides.Overridden.AsCString())
					: uLang::CUTF8String("member %s  overrides: not handled", Member.Name.AsCString());
				UE_LOGF(LogVerseTestIncremental, Display, "      %ls  %d:%d  %s", *LexToString(OverridesHandle.GetContentHash()).Left(8), MemberPlace.Row, MemberPlace.Column, OverridesText.AsCString());
				AddSemaFact(MemberPlace, OverridesText);
			}

			// What the member constrains: no line of one that constrains nothing
			const TQueryHandle<FMemberConstrainsText> ConstrainsHandle = QuerySession.RequestQuery(&FSession::MemberConstrainsTextQuery, ProjectHandle, Member.Definition);
			const FMemberConstrainsText Constrains = *ConstrainsHandle.Get();
			if (Constrains.Kind == EConstrainedDefinitionKind::Definition || Constrains.Kind == EConstrainedDefinitionKind::NotHandled)
			{
				const uLang::CUTF8String ConstrainsText = Constrains.Kind == EConstrainedDefinitionKind::Definition
					? uLang::CUTF8String("member %s  constrains %s", Member.Name.AsCString(), Constrains.Constrained.AsCString())
					: uLang::CUTF8String("member %s  constrains: not handled", Member.Name.AsCString());
				UE_LOGF(LogVerseTestIncremental, Display, "      %ls  %d:%d  %s", *LexToString(ConstrainsHandle.GetContentHash()).Left(8), MemberPlace.Row, MemberPlace.Column, ConstrainsText.AsCString());
				AddSemaFact(MemberPlace, ConstrainsText);
			}
		}

		PrintClassMembers(ProjectHandle, TypeMembers, Place);

		PrintClassDefinitions(ProjectHandle, DeclarationHandle, Place);
		PrintTypeSpecifiers(ProjectHandle, DeclarationHandle, Place);

		const TQueryHandle<FSuperTypes> SuperTypesHandle = QuerySession.RequestQuery(&SuperTypesQuery, ProjectHandle, DeclarationHandle);
		const FString Hash = LexToString(SuperTypesHandle.GetContentHash()).Left(8);

		// Copied: a request can run queries
		const FSuperTypes SuperTypes = *SuperTypesHandle.Get();
		if (SuperTypes.Kind == ESuperTypesKind::NoClass)
		{
			return;
		}

		uLang::CUTF8StringBuilder Text;
		if (SuperTypes.Kind == ESuperTypesKind::NotHandled)
		{
			Text.Append("super: not handled");
		}
		else
		{
			Text.Append("super  class ");
			if (!SuperTypes.SuperClass.Definition.Identity.IsZero())
			{
				Text.AppendFormat("%s  negative %s", DumpType(SuperTypes.SuperClass.PositiveType).AsCString(), DumpType(SuperTypes.SuperClass.NegativeType).AsCString());
			}
			else
			{
				Text.Append("none");
			}
			for (const FSuperType& SuperInterface : SuperTypes.SuperInterfaces)
			{
				Text.AppendFormat("  interface %s  negative %s", DumpType(SuperInterface.PositiveType).AsCString(), DumpType(SuperInterface.NegativeType).AsCString());
			}
		}
		UE_LOGF(LogVerseTestIncremental, Display, "      %ls  %s", *Hash, Text.AsCString());
		AddSemaFact(Place, Text.MoveToString());

		// What the class inherits, in the order of its closure: no line of a class that inherits nothing
		const TQueryHandle<FInheritanceClosure> ClosureHandle = QuerySession.RequestQuery(&InheritanceClosureQuery, ProjectHandle, DeclarationHandle);

		// Copied: a request can run queries
		const FInheritanceClosure Closure = *ClosureHandle.Get();
		uLang::CUTF8StringBuilder ClosureText;
		if (Closure.bCyclic)
		{
			ClosureText.Append("closure: inherits from itself");
		}
		else if (Closure.bNotHandled)
		{
			ClosureText.Append("closure: not handled");
		}
		else if (Closure.OriginalAndInherited.Num() > 1)
		{
			ClosureText.Append("closure");
			for (int32 Index = 1; Index < Closure.OriginalAndInherited.Num(); ++Index)
			{
				const FClassAtVersion& Entry = Closure.OriginalAndInherited[Index];
				ClosureText.AppendFormat("  %s", GetQualifiedName(*Entry.Class.Get()).AsCString());
				if (Entry.AvailableAtVersion != 0)
				{
					ClosureText.AppendFormat("@%llu", Entry.AvailableAtVersion);
				}
			}
		}
		else
		{
			return;
		}
		UE_LOGF(LogVerseTestIncremental, Display, "      %ls  %s", *LexToString(ClosureHandle.GetContentHash()).Left(8), ClosureText.AsCString());
		AddSemaFact(Place, ClosureText.MoveToString());
	}

	// One line per identifier of the member's dump, each with the content hash of the dump
	void PrintIdentifierDump(const TQueryHandle<FDesugaredProject>& ProjectHandle, const TQueryHandle<FDefinition>& DeclarationHandle, const uLang::CUTF8String& SnippetPath)
	{
		const TQueryHandle<FIdentifierDump> DumpHandle = QuerySession.RequestQuery(&IdentifierDumpQuery, ProjectHandle, DeclarationHandle);
		const FString Hash = LexToString(DumpHandle.GetContentHash()).Left(8);
		for (const FIdentifierLine& Line : DumpHandle.Get()->Lines)
		{
			UE_LOGF(LogVerseTestIncremental, Display, "      %ls  %d:%d  %s %s -> %s", *Hash, Line.Row, Line.Column, ToString(Line.Kind), Line.Text.AsCString(), GetResolutionText(Line).AsCString());
			SemaIdentifiers.Add(FPlacedIdentifier{SnippetPath, Line});
		}
	}

	// "  /a/b, /c  unresolved /d, /e": the modules a scoped level allows, then its paths that name no module, as the Legacy
	// side of `semacompare` has them (GetScopedPathsText)
	static uLang::CUTF8String GetScopedPathsText(TConstArrayView<TQueryHandle<FModuleParts>> Scopes, TConstArrayView<FOffsetString> UnresolvedScopePaths)
	{
		uLang::CUTF8StringBuilder Text;
		const char* Separator = "  ";
		for (const TQueryHandle<FModuleParts>& Scope : Scopes)
		{
			Text.AppendFormat("%s%s", Separator, Scope.Get()->Path.AsCString());
			Separator = ", ";
		}
		Separator = "  unresolved ";
		for (const FOffsetString& Path : UnresolvedScopePaths)
		{
			Text.AppendFormat("%s%s", Separator, Path.AsCString());
			Separator = ", ";
		}
		return Text.MoveToString();
	}

	// "access public", "access internal  default", "access scoped  /a/b, /c  unresolved /d": as the Legacy side of
	// `semacompare` has it (GetAccessFactText)
	static uLang::CUTF8String GetAccessLevelText(const FDefinitionAccessLevel& Access)
	{
		return Access.Kind != EDefinitionAccessLevelKind::HasLevel
			? uLang::CUTF8String("access: not handled")
			: uLang::CUTF8String("access %s%s%s", ToString(Access.Level), GetScopedPathsText(Access.Scopes, Access.UnresolvedScopePaths).AsCString(), Access.bStated ? "" : "  default");
	}

	// "kind struct": which of class, struct and interface a definition is, with the content hash of its query. Nothing of a
	// definition that is none.
	void PrintClassKind(const TQueryHandle<FDefinition>& DeclarationHandle, const FSemaFact& Place)
	{
		const TQueryHandle<FDefinitionKindText> KindHandle = QuerySession.RequestQuery(&FSession::DefinitionKindTextQuery, DeclarationHandle);
		if (!KindHandle.Get()->ClassKind.IsEmpty())
		{
			const uLang::CUTF8String Text("kind %s", KindHandle.Get()->ClassKind.AsCString());
			UE_LOGF(LogVerseTestIncremental, Display, "      %ls  %s", *LexToString(KindHandle.GetContentHash()).Left(8), Text.AsCString());
			AddSemaFact(Place, Text);
		}
	}

	// What the digest reads of a class, struct or interface, a scoped level, a type alias or a module alias besides its
	// access level, as the Legacy side of `semacompare` has it (ListTypeMemberFacts): which of the three a class is, the
	// modules of a level, the type an alias names and the module of an import, each with the content hash of its query
	void PrintTypeMemberFacts(const TQueryHandle<FDesugaredProject>& ProjectHandle, const TQueryHandle<FDefinition>& DeclarationHandle, const FSemaFact& Place)
	{
		// Copied: a request can run queries
		const FDefinitionKindText Kind = *QuerySession.RequestQuery(&FSession::DefinitionKindTextQuery, DeclarationHandle).Get();
		if (Kind.bHasKind && Kind.Kind == EDefinitionKind::TypeAlias)
		{
			const TQueryHandle<FDeclaredType> TypeHandle = QuerySession.RequestQuery(&DeclaredTypeQuery, ProjectHandle, DeclarationHandle);
			const FString Hash = LexToString(TypeHandle.GetContentHash()).Left(8);

			// Copied: a request can run queries
			const FDeclaredType Declared = *TypeHandle.Get();
			const FAliasType* PositiveAlias = Declared.Kind == ETypeExpressionKind::IsType ? Declared.PositiveType.Get()->As<FAliasType>() : nullptr;
			const FAliasType* NegativeAlias = Declared.Kind == ETypeExpressionKind::IsType ? Declared.NegativeType.Get()->As<FAliasType>() : nullptr;
			if (PositiveAlias == nullptr || NegativeAlias == nullptr)
			{
				UE_LOGF(LogVerseTestIncremental, Display, "      %ls  alias: not handled", *Hash);
				AddSemaFact(Place, "alias: not handled");
			}
			else
			{
				// Copied: a request can run queries
				const TQueryHandle<FType> PositiveType = PositiveAlias->AliasedType;
				const TQueryHandle<FType> NegativeType = NegativeAlias->AliasedType;
				const uLang::CUTF8String Text("alias %s  negative %s", TypeText(PositiveType).AsCString(), TypeText(NegativeType).AsCString());
				UE_LOGF(LogVerseTestIncremental, Display, "      %ls  %s", *Hash, Text.AsCString());
				AddSemaFact(Place, Text);
				AddSemaFact(Place, uLang::CUTF8String("alias structure %s  negative %s", DumpType(PositiveType).AsCString(), DumpType(NegativeType).AsCString()));
			}
		}
		else if (Kind.bHasKind && Kind.Kind == EDefinitionKind::ModuleAlias)
		{
			// Nothing of an import the legacy compiler makes an error of
			const TQueryHandle<FModuleReference> ModuleHandle = QuerySession.RequestQuery(&ModuleAliasQuery, DeclarationHandle);
			const FModuleReference& Module = *ModuleHandle.Get();
			if (Module.Kind != EModuleReferenceKind::Nothing)
			{
				const uLang::CUTF8String Text = Module.Kind == EModuleReferenceKind::NotHandled
					? uLang::CUTF8String("import: not handled")
					: uLang::CUTF8String("import %s", Module.Module.Get()->Path.AsCString());
				UE_LOGF(LogVerseTestIncremental, Display, "      %ls  %s", *LexToString(ModuleHandle.GetContentHash()).Left(8), Text.AsCString());
				AddSemaFact(Place, Text);
			}
		}
		else if (Kind.bScopedLevel)
		{
			// One that is handled has a module or a path that names none
			const TQueryHandle<FScopedAccessLevelDefinition> LevelHandle = QuerySession.RequestQuery(&ScopedAccessLevelDefinitionQuery, ProjectHandle, DeclarationHandle);
			const FScopedAccessLevelDefinition& Level = *LevelHandle.Get();
			const uLang::CUTF8String Text = Level.Scopes.IsEmpty() && Level.UnresolvedScopePaths.IsEmpty()
				? uLang::CUTF8String("scoped: not handled")
				: uLang::CUTF8String("scoped%s", GetScopedPathsText(Level.Scopes, Level.UnresolvedScopePaths).AsCString());
			UE_LOGF(LogVerseTestIncremental, Display, "      %ls  %s", *LexToString(LevelHandle.GetContentHash()).Left(8), Text.AsCString());
			AddSemaFact(Place, Text);
		}
		else
		{
			PrintClassKind(DeclarationHandle, Place);
		}
	}

	// One line for the access level of a definition, with the content hash of the query
	void PrintDefinitionAccessLevel(const TQueryHandle<FDesugaredProject>& ProjectHandle, const TQueryHandle<FDefinition>& DeclarationHandle, const FSemaFact& Place)
	{
		const TQueryHandle<FDefinitionAccessLevel> AccessHandle = QuerySession.RequestQuery(&DefinitionAccessLevelQuery, ProjectHandle, DeclarationHandle);
		const FString Hash = LexToString(AccessHandle.GetContentHash()).Left(8);

		const uLang::CUTF8String Text = GetAccessLevelText(*AccessHandle.Get());
		UE_LOGF(LogVerseTestIncremental, Display, "      %ls  %s", *Hash, Text.AsCString());
		AddSemaFact(Place, Text);
	}

	// "var access private", "var access public  default": who can write a `var` data definition, with the content hash of the
	// query. Nothing of data that is no `var`.
	void PrintVarAccessLevel(const TQueryHandle<FDesugaredProject>& ProjectHandle, const TQueryHandle<FDefinition>& DeclarationHandle, const FSemaFact& Place)
	{
		if (!DeclarationHandle.Get()->bVar)
		{
			return;
		}
		const TQueryHandle<FDefinitionAccessLevel> AccessHandle = QuerySession.RequestQuery(&DefinitionVarAccessLevelQuery, ProjectHandle, DeclarationHandle);
		const uLang::CUTF8String Text("var %s", GetAccessLevelText(*AccessHandle.Get()).AsCString());
		UE_LOGF(LogVerseTestIncremental, Display, "      %ls  %s", *LexToString(AccessHandle.GetContentHash()).Left(8), Text.AsCString());
		AddSemaFact(Place, Text);
	}

	// "has default" of a data definition and "has body" of a function that is written with a value, which the digest writes
	// as `= external{}`: syntax of the declaration, so the hash is the declaration's
	void PrintHasValue(const TQueryHandle<FDefinition>& DeclarationHandle, const FSemaFact& Place, const char* Text)
	{
		if (static_cast<const VerseInc::CExprDefinition&>(*DeclarationHandle.Get()->Node.Get()).Value())
		{
			UE_LOGF(LogVerseTestIncremental, Display, "      %ls  %hs", *LexToString(DeclarationHandle.GetContentHash()).Left(8), Text);
			AddSemaFact(Place, Text);
		}
	}

	// One line for the number literal a data definition is initialized with, or for a value that is analyzed to an error, with
	// the content hash of the query
	void PrintDataDefinitionValue(const TQueryHandle<FDesugaredProject>& ProjectHandle, const TQueryHandle<FDefinition>& DeclarationHandle, const FSemaFact& Definition)
	{
		// The literal is under its `-`, if it has any
		const VerseInc::CExpressionBase* Value = static_cast<const VerseInc::CExprDefinition&>(*DeclarationHandle.Get()->Node.Get()).Value().Get();
		while (Value != nullptr && Value->GetNodeType() == VerseInc::EAstNodeType::Invoke_UnaryArithmetic)
		{
			Value = static_cast<const VerseInc::CExprUnaryArithmetic&>(*Value).Operand().Get();
		}
		if (Value == nullptr)
		{
			return;
		}

		// TODO: every other value. Of one only an error has a line.
		const bool bNumber = Value->GetNodeType() == VerseInc::EAstNodeType::Literal_Number;

		const TQueryHandle<FDataDefinitionValue> ValueHandle = QuerySession.RequestQuery(&DataDefinitionValueQuery, ProjectHandle, DeclarationHandle);
		const FString Hash = LexToString(ValueHandle.GetContentHash()).Left(8);

		// Copied: a request can run queries
		const FDataDefinitionValue Result = *ValueHandle.Get();
		uLang::CUTF8String Text(bNumber ? "number: not handled" : "");
		if (Result.Kind == EDataDefinitionValueKind::Analyzed)
		{
			// The value is inside the CExprInvokeType that applies the definition's type to it, of a `var` inside the
			// CExprNewPointer around that
			const FAnalyzedExpression& Tree = Result.Value;
			int32 Node = Tree.Root;
			if (Tree.Nodes[Node].GetNodeType() == VerseInc::EAstNodeType::Invoke_NewPointer)
			{
				Node = Tree.GetChildren(Node)[0];
			}
			if (Tree.Nodes[Node].GetNodeType() == VerseInc::EAstNodeType::Invoke_Type)
			{
				Node = Tree.GetInvokeType(Node).Argument;
			}
			if (Tree.Nodes[Node].GetNodeType() == VerseInc::EAstNodeType::Literal_Number)
			{
				const FAnalyzedNumber& Number = Tree.GetNumber(Node);
				const uLang::CUTF8String Type = TypeText(Tree.Nodes[Node].ResultType);
				Text = Number.bFloat
					? uLang::CUTF8String("number %.17g  type %s", Number.FloatValue, Type.AsCString())
					: uLang::CUTF8String("number %lld  type %s", static_cast<long long>(Number.IntValue), Type.AsCString());
			}
			else if (Tree.Nodes[Node].GetNodeType() == VerseInc::EAstNodeType::Error_)
			{
				Text = "value: error";
				Value = Tree.GetSource(Node);
			}
			else if (!bNumber)
			{
				return;
			}
		}
		else if (!bNumber)
		{
			return;
		}

		FSemaFact Place;
		Place.Path = Definition.Path;
		if (const VerseLegacy::Verse::Vst::Node* VstNode = Value->GetMappedVstNode().Get())
		{
			Place.Row = VstNode->Whence().BeginRow() + 1;
			Place.Column = VstNode->Whence().BeginColumn() + 1;
		}
		if (Text.IsEmpty())
		{
			// An identifier that is no error has no line: its node is in the identifier dump
			return;
		}
		UE_LOGF(LogVerseTestIncremental, Display, "      %ls  %d:%d  %s", *Hash, Place.Row, Place.Column, Text.AsCString());
		AddSemaFact(Place, Text);
	}

	// One line for the type an expression in type position denotes, with the content hash of the type expression
	void PrintTypeExpression(const TQueryHandle<FTypeExpression>& TypeHandle, const VerseInc::CExpressionBase& Expression, const FSemaFact& Definition)
	{
		// Copied: a request can run queries
		const FTypeExpression TypeExpression = *TypeHandle.Get();

		// An option type former that is no type had data in it, which took its place (AnalyzeOptionTypeFormer)
		const VerseInc::CExpressionBase* Placed = &Expression;
		while (Placed->GetNodeType() == VerseInc::EAstNodeType::Invoke_OptionFormer && TypeExpression.Kind == ETypeExpressionKind::NotType)
		{
			Placed = static_cast<const VerseInc::CExprOptionTypeFormer&>(*Placed).GetInnerTypeAst().Get();
		}

		FSemaFact Place;
		Place.Path = Definition.Path;
		if (const VerseLegacy::Verse::Vst::Node* VstNode = Placed->GetMappedVstNode().Get())
		{
			Place.Row = VstNode->Whence().BeginRow() + 1;
			Place.Column = VstNode->Whence().BeginColumn() + 1;
		}

		const FString Hash = LexToString(TypeHandle.GetContentHash()).Left(8);

		if (TypeExpression.Kind == ETypeExpressionKind::NotType || TypeExpression.Kind == ETypeExpressionKind::IsFunction
			|| (TypeExpression.Kind == ETypeExpressionKind::IsType && TypeExpression.PositiveType.Get()->Kind == ETypeKind::Unknown))
		{
			// A value, a function among them, or an error node, whose type is the unknown type: the type of neither is a
			// type of types
			UE_LOGF(LogVerseTestIncremental, Display, "        %ls  %d:%d  value domain: not a type", *Hash, Place.Row, Place.Column);
			AddSemaFact(Place, "value domain: not a type");
			return;
		}
		if (TypeExpression.Kind != ETypeExpressionKind::IsType)
		{
			UE_LOGF(LogVerseTestIncremental, Display, "        %ls  %d:%d  value domain: not handled", *Hash, Place.Row, Place.Column);
			AddSemaFact(Place, "value domain: not handled");
			return;
		}

		// The alias, as the legacy Ast has it
		uLang::CUTF8String Alias;
		if (!TypeExpression.Definition.Identity.IsZero())
		{
			if (const FAliasType* AliasType = TypeExpression.PositiveType.Get()->As<FAliasType>())
			{
				Alias = uLang::CUTF8String("  alias %s", GetQualifiedName(AliasType->Definition).AsCString());
			}
		}
		const uLang::CUTF8String Text("value domain: %s  negative %s%s",
			TypeText(TypeExpression.PositiveType).AsCString(), TypeText(TypeExpression.NegativeType).AsCString(), Alias.AsCString());
		UE_LOGF(LogVerseTestIncremental, Display, "        %ls  %d:%d  %s", *Hash, Place.Row, Place.Column, Text.AsCString());
		AddSemaFact(Place, Text);
	}

	// One line per glitch of the snippet, each with the content hash of the snippet's glitches
	void PrintSnippetGlitches(const TQueryHandle<FDesugaredProject>& ProjectHandle, const TQueryHandle<FDesugaredSnippet>& SnippetHandle, const TQueryHandle<FScope>& ScopeHandle)
	{
		const TQueryHandle<FSnippetGlitches> GlitchesHandle = QuerySession.RequestQuery(&SnippetGlitchesQuery, ProjectHandle, SnippetHandle, TLazyQueryHandle<FScope>(ScopeHandle));
		const FString Hash = LexToString(GlitchesHandle.GetContentHash()).Left(8);
		for (const FGlitchRecord& Glitch : GlitchesHandle.Get()->Glitches)
		{
			const FSemaFact Fact = MakeGlitchFact(Glitch);
			UE_LOGF(LogVerseTestIncremental, Display, "    %ls  %d:%d  %s", *Hash, Fact.Row, Fact.Column, Fact.Text.AsCString());
			SemaFacts.Add(Fact);
		}

		// A check that is not made, which may report what the glitches above do not have
		for (const FNotHandledCheck& NotHandled : GlitchesHandle.Get()->NotHandled)
		{
			FSemaFact Fact;
			Fact.Path = SnippetHandle.Get()->Path;
			Fact.Row = static_cast<int32>(NotHandled.Row) + 1;
			Fact.Column = static_cast<int32>(NotHandled.Column) + 1;
			Fact.Text = uLang::CUTF8String("%s: not handled", NotHandled.What.AsCString());
			UE_LOGF(LogVerseTestIncremental, Display, "    %ls  %d:%d  %s", *Hash, Fact.Row, Fact.Column, Fact.Text.AsCString());
			SemaFacts.Add(Fact);
		}
	}

	// One line per glitch on the package, which has no place, each with the content hash of the package's glitches
	void PrintPackageGlitches(const TQueryHandle<FDesugaredProject>& ProjectHandle, const TQueryHandle<FDesugaredPackage>& PackageHandle)
	{
		const TQueryHandle<FPackageGlitches> GlitchesHandle = QuerySession.RequestQuery(&PackageGlitchesQuery, ProjectHandle, PackageHandle);
		const FString Hash = LexToString(GlitchesHandle.GetContentHash()).Left(8);
		for (const FGlitchRecord& Glitch : GlitchesHandle.Get()->Glitches)
		{
			const FSemaFact Fact = MakeGlitchFact(Glitch);
			UE_LOGF(LogVerseTestIncremental, Display, "  %ls  %s", *Hash, Fact.Text.AsCString());
			SemaFacts.Add(Fact);
		}
	}

	// One line for the snippet, then one per top-level member: where it is, what it declares, and its name.
	// Under a data definition, its type and the type its value domain denotes, its access level, the number it is initialized with, then what each name of its attributes and type is found to be from the snippet's scope.
	// Then the snippet's glitches.
	// Each line starts with the content hash of what it shows, to see what an edit changes.
	void PrintSnippetDeclarations(const TQueryHandle<FDesugaredProject>& ProjectHandle, const TQueryHandle<FDesugaredSnippet>& SnippetHandle, const TQueryHandle<FScope>& ScopeHandle)
	{
		const uLang::CUTF8String SnippetPath = SnippetHandle.Get()->Path;
		if (!SnippetHandle.Get()->bDesugared)
		{
			UE_LOGF(LogVerseTestIncremental, Display, "  A snippet with errors, which has no Ast");
			PrintSnippetGlitches(ProjectHandle, SnippetHandle, ScopeHandle);
			return;
		}

		const TQueryHandle<FSnippetDeclarations> DeclarationsHandle = QuerySession.RequestQuery(&SnippetDeclarationsQuery, SnippetHandle, TLazyQueryHandle<FScope>(ScopeHandle));
		UE_LOGF(LogVerseTestIncremental, Display, "  %ls  %s", *LexToString(DeclarationsHandle.GetContentHash()).Left(8), SnippetPath.AsCString());

		PrintDeclarations(ProjectHandle, DeclarationsHandle, SnippetPath);

		PrintSnippetGlitches(ProjectHandle, SnippetHandle, ScopeHandle);
	}

	// Each declaration as PrintSnippetDeclarations says, and after a `module{..}` definition the module it gives a part and the
	// members of its body, in the same way
	void PrintDeclarations(const TQueryHandle<FDesugaredProject>& ProjectHandle, const TQueryHandle<FSnippetDeclarations>& DeclarationsHandle, const uLang::CUTF8String& SnippetPath)
	{
		for (const TQueryHandle<FDefinition>& DeclarationHandle : DeclarationsHandle.Get()->Declarations)
		{
			const FDefinition& Declaration = *DeclarationHandle.Get();
			const TQueryHandle<FScope> ScopeHandle = Declaration.Scope;

			int32 Row = 0;
			int32 Column = 0;
			if (const VerseLegacy::Verse::Vst::Node* VstNode = Declaration.Node.Get()->GetMappedVstNode().Get())
			{
				Row = VstNode->Whence().BeginRow() + 1;
				Column = VstNode->Whence().BeginColumn() + 1;
			}
			UE_LOGF(LogVerseTestIncremental, Display, "    %ls  %d:%d  %s%s%s  %s", *LexToString(DeclarationHandle.GetContentHash()).Left(8), Row, Column,
				Declaration.bVar ? "var " : "", Declaration.bLive ? "live " : "", ToString(Declaration.Kind), Declaration.Name.AsCString());

			if (Declaration.Kind == EDeclarationKind::Data)
			{
				// Copied: a request can run queries
				TArray<uLang::CUTF8String> Names;
				GetLookedUpNames(*Declaration.Node.Get(), Names);

				// The facts `semacompare` has the Legacy compiler's side of
				FSemaFact Place;
				Place.Path = SnippetPath;
				Place.Row = Row;
				Place.Column = Column;
				const bool bLive = IsLive(Declaration, *QuerySession.RequestQuery(&DataDefinitionTypeQuery, ProjectHandle, DeclarationHandle).Get());
				AddSemaFact(Place, uLang::CUTF8String("%s%s%s  %s", Declaration.bVar ? "var " : "", bLive ? "live " : "", ToString(Declaration.Kind), Declaration.Name.AsCString()));
				AddSemaFact(Place, uLang::CUTF8String("qualified %s", GetQualifiedName(Declaration).AsCString()));

				PrintDataDefinitionType(ProjectHandle, DeclarationHandle, Place, &RelatedData);
				PrintDefinitionAccessLevel(ProjectHandle, DeclarationHandle, Place);
				PrintSpecifiers(ProjectHandle, DeclarationHandle, Place, "", false);
				PrintVarAccessLevel(ProjectHandle, DeclarationHandle, Place);
				PrintHasValue(DeclarationHandle, Place, "has default");
				PrintDataDefinitionValue(ProjectHandle, DeclarationHandle, Place);
				for (const uLang::CUTF8String& Name : Names)
				{
					PrintLookup(ScopeHandle, Name);
					PrintResolved(ScopeHandle, Name);
				}
			}
			else if (Declaration.Kind == EDeclarationKind::Function)
			{
				FSemaFact Place;
				Place.Path = SnippetPath;
				Place.Row = Row;
				Place.Column = Column;
				AddSemaFact(Place, uLang::CUTF8String("function  %s", Declaration.Name.AsCString()));
				AddSemaFact(Place, uLang::CUTF8String("qualified %s", GetQualifiedName(Declaration).AsCString()));

				PrintFunctionSignature(ProjectHandle, DeclarationHandle, Place, &RelatedFunctions);
				PrintDefinitionAccessLevel(ProjectHandle, DeclarationHandle, Place);
				PrintSpecifiers(ProjectHandle, DeclarationHandle, Place, "", true);
				PrintHasValue(DeclarationHandle, Place, "has body");
				PrintClassKind(DeclarationHandle, Place);

				// The class of a parametric type
				PrintTypeScope(ProjectHandle, DeclarationHandle, Place);
			}
			else if (Declaration.Kind == EDeclarationKind::TypeDefinition || Declaration.Kind == EDeclarationKind::TypeUnlessDefined || Declaration.Kind == EDeclarationKind::TypeIfGenerators
				|| Declaration.Kind == EDeclarationKind::TypeAlias || Declaration.Kind == EDeclarationKind::Import)
			{
				// A class, struct or interface, an enumeration, a scoped level, a type alias or a module alias
				FSemaFact Place;
				Place.Path = SnippetPath;
				Place.Row = Row;
				Place.Column = Column;
				PrintDefinitionAccessLevel(ProjectHandle, DeclarationHandle, Place);
				PrintSpecifiers(ProjectHandle, DeclarationHandle, Place, "", false);
				PrintTypeMemberFacts(ProjectHandle, DeclarationHandle, Place);
				if (Declaration.Kind == EDeclarationKind::TypeDefinition)
				{
					PrintTypeScope(ProjectHandle, DeclarationHandle, Place);
				}
			}

			PrintIdentifierDump(ProjectHandle, DeclarationHandle, SnippetPath);

			if (Declaration.Kind == EDeclarationKind::Module)
			{
				// As GetDefinedModule: the module of the name in the module the definition is written in
				const TQueryHandle<FModuleParts> WrittenIn = GetModule(Declaration);
				const uLang::CUTF8String ModulePath = GetSubmodulePath(WrittenIn.Get()->Path, Declaration.Name);
				const TQueryHandle<FModuleParts> PartsHandle = QuerySession.RequestQuery(&ModulePartsQuery, ProjectHandle, WrittenIn.Get()->Root, ModulePath);
				if (PartsHandle.Get()->Parts.ContainsByPredicate([&DeclarationHandle](const FModulePart& Part) { return Part.Definition == DeclarationHandle; }))
				{
					const TQueryHandle<FModuleMembers> MembersHandle = QuerySession.RequestQuery(&ModuleMembersQuery, PartsHandle);
					UE_LOGF(LogVerseTestIncremental, Display, "      %ls  a part of module %s, %d parts", *LexToString(MembersHandle.GetContentHash()).Left(8), ModulePath.AsCString(), PartsHandle.Get()->Parts.Num());
					PrintModuleParts(PartsHandle, Declaration.Scope.Get()->Package, "        ");
				}
				else
				{
					UE_LOGF(LogVerseTestIncremental, Display, "      no part of module %s", ModulePath.AsCString());
				}
				PrintDeclarations(ProjectHandle, QuerySession.RequestQuery(&ModuleBodyDeclarationsQuery, DeclarationHandle), SnippetPath);
			}
		}
	}

	static const char* GetPackageName(const TQueryHandle<FDesugaredPackage>& PackageHandle)
	{
		return PackageHandle.Get()->Settings.Get()->Name.AsCString();
	}

	static void CountModule(const TQueryHandle<FDesugaredModule>& ModuleHandle, int32& NumModules, int32& NumSnippets)
	{
		const FDesugaredModule* Module = ModuleHandle.Get();
		++NumModules;
		NumSnippets += Module->Snippets.Num();
		for (const TQueryHandle<FDesugaredModule>& Submodule : Module->Submodules)
		{
			CountModule(Submodule, NumModules, NumSnippets);
		}
	}

	// One line per module under the handle, indented by its depth
	static void PrintModule(const TQueryHandle<FDesugaredModule>& ModuleHandle, int32 Depth)
	{
		const FDesugaredModule* Module = ModuleHandle.Get();

		int32 NumAsts = 0;
		for (const TQueryHandle<FDesugaredSnippet>& SnippetHandle : Module->Snippets)
		{
			NumAsts += SnippetHandle.Get()->bDesugared ? 1 : 0;
		}

		TAnsiStringBuilder<256> Line;
		for (int32 Index = 0; Index < Depth; ++Index)
		{
			Line << "  ";
		}
		Line << (Module->Name.IsEmpty() ? "<root>" : Module->Name.AsCString());
		if (Module->bLegacyPublic)
		{
			Line << " (has a .vmodule file)";
		}
		UE_LOGF(LogVerseTestIncremental, Display, "        %s: %d source files, %d desugared, %d submodules", Line.ToString(), Module->Snippets.Num(), NumAsts, Module->Submodules.Num());

		for (const TQueryHandle<FDesugaredModule>& Submodule : Module->Submodules)
		{
			PrintModule(Submodule, Depth + 1);
		}
	}

	// The digest a package is compiled from, or null. The requests are those DesugarProjectQuery made, so nothing runs.
	const FOffsetString* FindCompiledDigest(const TQueryHandle<FPackageSettings>& Settings, uint32 UploadedAtFNVersion)
	{
		const TQueryHandle<FProjectLayout> LayoutHandle = QuerySession.RequestQuery(&ProjectLayoutQuery, ProjectFilePath);
		QuerySession.Execute(LayoutHandle);
		for (const FProjectPackage& Package : LayoutHandle.Get()->Packages)
		{
			if (Package.Settings == Settings)
			{
				const TQueryHandle<FPackageModules> ModulesHandle = QuerySession.RequestQuery(&PackageModulesQuery, Package.Settings, Package.Files, UploadedAtFNVersion);
				QuerySession.Execute(ModulesHandle);
				const FPackageModules* Modules = ModulesHandle.Get();
				return IsCompiledFromDigest(*Settings.Get(), *Modules) ? &Modules->DigestPath : nullptr;
			}
		}
		return nullptr;
	}

	// The compilation units in order, the packages of each with what they depend on, and the modules of each package
	void PrintDesugaredProject(const FDesugaredProject& Project, uint32 UploadedAtFNVersion)
	{
		UE_LOGF(LogVerseTestIncremental, Display, "  Project `%s`: %d compilation units", Project.Name.AsCString(), Project.CompilationUnits.Num());

		for (int32 UnitIndex = 0; UnitIndex < Project.CompilationUnits.Num(); ++UnitIndex)
		{
			const FCompilationUnit* Unit = Project.CompilationUnits[UnitIndex].Get();
			UE_LOGF(LogVerseTestIncremental, Display, "    Unit %d: %d packages", UnitIndex + 1, Unit->Packages.Num());

			for (const FCompilationUnitPackage& UnitPackage : Unit->Packages)
			{
				TAnsiStringBuilder<512> Dependencies;
				for (const TQueryHandle<FDesugaredPackage>& Dependency : UnitPackage.Dependencies)
				{
					Dependencies << (Dependencies.Len() > 0 ? ", " : "") << GetPackageName(Dependency);
				}

				const FDesugaredPackage* Package = UnitPackage.Package.Get();
				UE_LOGF(LogVerseTestIncremental, Display, "      %s: dialect %s, Verse version %u, uploaded at %u", GetPackageName(UnitPackage.Package),
					VerseLegacy::ToString(Package->Dialect.Get()->Dialect), Package->EffectiveVerseVersion, Package->UploadedAtFNVersion);
				UE_LOGF(LogVerseTestIncremental, Display, "        depends on: %s", Dependencies.Len() > 0 ? Dependencies.ToString() : "nothing");

				if (const FOffsetString* DigestPath = FindCompiledDigest(Package->Settings, UploadedAtFNVersion))
				{
					UE_LOGF(LogVerseTestIncremental, Display, "        compiled from its digest %s", DigestPath->AsCString());
				}
				else
				{
					int32 NumModules = 0;
					int32 NumSnippets = 0;
					CountModule(Package->RootModule, NumModules, NumSnippets);
					UE_LOGF(LogVerseTestIncremental, Display, "        %d modules, %d source files", NumModules, NumSnippets);
					PrintModule(Package->RootModule, 0);
				}
			}
		}
	}

	// Reports the glitches of the snippet, and counts it.
	static void ReportSnippet(const TQueryHandle<FDesugaredSnippet>& SnippetHandle, VerseLegacy::CDiagnostics& Diagnostics, int32& NumSnippets)
	{
		++NumSnippets;
		for (const FGlitchRecord& Glitch : SnippetHandle.Get()->Glitches)
		{
			Diagnostics.AppendGlitch(MakeGlitch(Glitch));
		}
	}

	// Reports the glitches of the snippets in the module and its submodules, and counts the snippets.
	static void ReportModule(const TQueryHandle<FDesugaredModule>& ModuleHandle, VerseLegacy::CDiagnostics& Diagnostics, int32& NumSnippets)
	{
		const FDesugaredModule* Module = ModuleHandle.Get();
		for (const TQueryHandle<FDesugaredSnippet>& SnippetHandle : Module->Snippets)
		{
			ReportSnippet(SnippetHandle, Diagnostics, NumSnippets);
		}

		for (const TQueryHandle<FDesugaredModule>& SubmoduleHandle : Module->Submodules)
		{
			ReportModule(SubmoduleHandle, Diagnostics, NumSnippets);
		}
	}

	// Desugars the open project through DesugarProjectQuery, and reports the glitches.
	// For the `desugar` command, until the build uses the desugar queries.
	static void DesugarReportQuery(IQueryContext& Context, TOutputHandle<FBuildRecord> OutHandle, uLang::CUTF8String ProjectPath)
	{
		FBuildRecord Record;
		const uLang::TSRef<VerseLegacy::CDiagnostics> Diagnostics = uLang::TSRef<VerseLegacy::CDiagnostics>::New();

		const FDesugaredProject* Project = Context.Execute(DesugarProjectQuery, ProjectPath).Get();
		for (const FGlitchRecord& Glitch : Project->Glitches)
		{
			Diagnostics->AppendGlitch(MakeGlitch(Glitch));
		}

		for (const TQueryHandle<FCompilationUnit>& UnitHandle : Project->CompilationUnits)
		{
			for (const FCompilationUnitPackage& Package : UnitHandle.Get()->Packages)
			{
				const FDesugaredPackage* Desugared = Package.Package.Get();
				++Record.NumPackages;

				for (const FGlitchRecord& Glitch : Desugared->Glitches)
				{
					Diagnostics->AppendGlitch(MakeGlitch(Glitch));
				}

				ReportModule(Desugared->RootModule, *Diagnostics, Record.NumSnippets);
			}
		}

		Record.NumErrors = Diagnostics->GetErrorNum();
		Record.NumWarnings = Diagnostics->GetWarningNum();
		Record.bSucceeded = Record.NumErrors == 0;
		for (const uLang::TSRef<VerseLegacy::SGlitch>& Glitch : Diagnostics->GetGlitches())
		{
			Record.Glitches.Add(MakeGlitchRecord(*Glitch));
		}

		OutHandle.Finalize(MoveTemp(Record));
	}

	TArray<FString> GetSearchPaths(const FString& Path) const
	{
		TArray<FString> SearchPaths;
		if (FPaths::IsRelative(Path))
		{
			for (const FString* BaseDirectory : {&TestProjectsDirectory, &RootDirectory, &LaunchDirectory})
			{
				if (!BaseDirectory->IsEmpty())
				{
					SearchPaths.AddUnique(FPaths::ConvertRelativePathToFull(*BaseDirectory, Path));
				}
			}
		}
		if (SearchPaths.IsEmpty())
		{
			SearchPaths.Add(FPaths::ConvertRelativePathToFull(Path));
		}
		return SearchPaths;
	}

	// The .versetest file or directory a test command names. False, after saying why, if the command cannot run.
	bool FindTests(const FString& Path, const TCHAR* Usage, uLang::CUTF8String& OutPath)
	{
		if (Path.IsEmpty())
		{
			UE_LOGF(LogVerseTestIncremental, Display, "Usage: %ls", Usage);
			return false;
		}
		if (!HasProject())
		{
			UE_LOGF(LogVerseTestIncremental, Display, "No project is open. Open the one the tests compile against, such as `open VerseTestScript`.");
			return false;
		}

		const TArray<FString> SearchPaths = GetSearchPaths(Path);
		const FString* FoundPath = SearchPaths.FindByPredicate([](const FString& SearchPath) { return FPaths::FileExists(SearchPath) || FPaths::DirectoryExists(SearchPath); });
		if (FoundPath == nullptr)
		{
			UE_LOGF(LogVerseTestIncremental, Display, "Could not find `%ls`. Looked for:", *Path);
			for (const FString& SearchPath : SearchPaths)
			{
				UE_LOGF(LogVerseTestIncremental, Display, "  %ls", *SearchPath);
			}
			return false;
		}

		OutPath = uLang::FilePathUtils::NormalizePath(ToUtf8String(*FoundPath));
		return true;
	}

	// Runs .versetest files with the Legacy test runner, against the packages of the open project.
	void Test(const FString& Path, bool bParseOnly)
	{
		uLang::CUTF8String FullPath;
		if (FindTests(Path, TEXT("test [-parse] <file or directory>"), FullPath))
		{
			bTestFailed |= !VerseLegacy::RunTestScripts(ProjectFilePath, FullPath, /*bVerbose =*/false, bParseOnly, /*bIdentifiers =*/false, nullptr);
		}
	}

	static FString DescribeGlitches(TConstArrayView<FGlitchRecord> Glitches)
	{
		FString Text;
		for (const FGlitchRecord& Glitch : Glitches)
		{
			const uint16 Code = VerseLegacy::GetDiagnosticInfo(static_cast<VerseLegacy::EDiagnostic>(Glitch.Id)).ReferenceCode;
			Text += FString::Printf(TEXT(" %u at (%u,%u, %u,%u) \"%s\""), Code, Glitch.BeginRow + 1, Glitch.BeginColumn + 1, Glitch.EndRow + 1, Glitch.EndColumn + 1, *ToFString(Glitch.Message.ToStringView()));
		}
		return Glitches.IsEmpty() ? FString(TEXT(" none")) : Text;
	}

	static bool IsSameGlitch(const FGlitchRecord& A, const FGlitchRecord& B)
	{
		return A.Id == B.Id && A.Message == B.Message && A.SnippetPath == B.SnippetPath
			&& A.BeginRow == B.BeginRow && A.BeginColumn == B.BeginColumn
			&& A.EndRow == B.EndRow && A.EndColumn == B.EndColumn;
	}

	// If bAnyOrder, each glitch of A is matched with one of B wherever it is.
	static bool SameGlitches(TConstArrayView<FGlitchRecord> A, TConstArrayView<FGlitchRecord> B, bool bAnyOrder = false)
	{
		if (A.Num() != B.Num())
		{
			return false;
		}
		if (!bAnyOrder)
		{
			for (int32 Index = 0; Index < A.Num(); ++Index)
			{
				if (!IsSameGlitch(A[Index], B[Index]))
				{
					return false;
				}
			}
			return true;
		}

		TArray<const FGlitchRecord*> Unmatched;
		for (const FGlitchRecord& Glitch : B)
		{
			Unmatched.Add(&Glitch);
		}
		for (const FGlitchRecord& Glitch : A)
		{
			const int32 Index = Unmatched.IndexOfByPredicate([&Glitch](const FGlitchRecord* Other) { return IsSameGlitch(Glitch, *Other); });
			if (Index == INDEX_NONE)
			{
				return false;
			}
			Unmatched.RemoveAtSwap(Index);
		}
		return true;
	}

	// The glitches of A that B has not. Each glitch of B stands for one of A.
	static TArray<FGlitchRecord> GetGlitchesNotIn(TConstArrayView<FGlitchRecord> A, TConstArrayView<FGlitchRecord> B)
	{
		TArray<const FGlitchRecord*> Unmatched;
		for (const FGlitchRecord& Glitch : B)
		{
			Unmatched.Add(&Glitch);
		}
		TArray<FGlitchRecord> Result;
		for (const FGlitchRecord& Glitch : A)
		{
			const int32 Index = Unmatched.IndexOfByPredicate([&Glitch](const FGlitchRecord* Other) { return IsSameGlitch(Glitch, *Other); });
			if (Index == INDEX_NONE)
			{
				Result.Add(Glitch);
			}
			else
			{
				Unmatched.RemoveAtSwap(Index);
			}
		}
		return Result;
	}

	// Glitches with each 3552 of a type variable in the type of a `var` member left out where it is in the list before, with
	// the same range and text. The legacy compiler reports it again for each object it has of the member's class
	// (ValidateFunctionTypeVariableVarUse); CheckFunctionDefinition reports it once.
	static TArray<FGlitchRecord> GetGlitchesWithoutRepeatedVarUse(TConstArrayView<FGlitchRecord> Glitches)
	{
		TArray<FGlitchRecord> Result;
		for (const FGlitchRecord& Glitch : Glitches)
		{
			const bool bRepeated = Glitch.Id == static_cast<uint16>(VerseLegacy::EDiagnostic::ErrSemantic_Unsupported)
				&& FCStringAnsi::Strncmp(Glitch.Message.AsCString(), "An implicit type parameter (", 28) == 0
				&& Result.ContainsByPredicate([&Glitch](const FGlitchRecord& Other) { return IsSameGlitch(Glitch, Other); });
			if (!bRepeated)
			{
				Result.Add(Glitch);
			}
		}
		return Result;
	}

	static bool IsParserAssert(const uLang::CUTF8String& Macro)
	{
		return Macro == "assert_valid_syntax" || Macro == "assert_syntax_error" || Macro == "assert_roundtrip";
	}

	// The asserts of one kind of a run
	struct FSemanticAssertCounts
	{
		// Run by the Legacy runner
		int32 NumLegacy = 0;

		// Of those, run by the queries
		int32 NumRun = 0;

		// Of those, passed by the queries with the glitches Legacy has, in any order
		int32 NumPassed = 0;

		// Of those, with a line Legacy repeats taken as one (GetGlitchesWithoutRepeatedVarUse)
		int32 NumRepeatedLine = 0;

		// Of those that passed, with the line of a `phase` or `decided` entry of the override file, not compared with Legacy
		int32 NumPassedByEntry = 0;

		FSemanticAssertCounts& operator+=(const FSemanticAssertCounts& Other)
		{
			NumLegacy += Other.NumLegacy;
			NumRun += Other.NumRun;
			NumPassed += Other.NumPassed;
			NumRepeatedLine += Other.NumRepeatedLine;
			NumPassedByEntry += Other.NumPassedByEntry;
			return *this;
		}
	};

	// The asserts of a run that semantic analysis decides
	struct FSemanticCounts
	{
		FSemanticAssertCounts Errors;
		FSemanticAssertCounts Valid;

		// Those with an entry of the override file, and of them those that pass, by EAssertOverrideReason
		int32 NumOverridden[4] = {};
		int32 NumOverriddenPassed[4] = {};

		// Those that list the codes the queries report, in another order than that of their places
		int32 NumOtherOrder = 0;

		// Those that pass through the queries and have a check that is not made (FTestAssertResult::NotHandled)
		int32 NumPassedNotHandled = 0;

		// A line for each with a `phase` or `decided` entry: the reason, the script, the line, what the entry makes of the head
		// of the assert and whether it passes
		TArray<FString> NotCompared;

		// Of those with a `phase` or `decided` entry, the assert_valid the entry makes an assert_semantic_error: code that is
		// valid for Legacy and an error by the entry
		int32 NumValidMadeError = 0;

		FSemanticCounts& operator+=(const FSemanticCounts& Other)
		{
			NotCompared.Append(Other.NotCompared);
			Errors += Other.Errors;
			Valid += Other.Valid;
			for (int32 Reason = 0; Reason < UE_ARRAY_COUNT(NumOverridden); ++Reason)
			{
				NumOverridden[Reason] += Other.NumOverridden[Reason];
				NumOverriddenPassed[Reason] += Other.NumOverriddenPassed[Reason];
			}
			NumOtherOrder += Other.NumOtherOrder;
			NumPassedNotHandled += Other.NumPassedNotHandled;
			NumValidMadeError += Other.NumValidMadeError;
			return *this;
		}
	};

	static void PrintAssertSide(const TCHAR* Side, const FTestAssertResult* Assert)
	{
		if (Assert == nullptr)
		{
			UE_LOGF(LogVerseTestIncremental, Display, "    %ls not run", Side);
			return;
		}
		UE_LOGF(LogVerseTestIncremental, Display, "    %ls %ls, glitches:%ls", Side, Assert->bPassed ? TEXT("passed") : TEXT("failed"), *DescribeGlitches(Assert->Glitches));
		if (!Assert->Printed.IsEmpty())
		{
			UE_LOGF(LogVerseTestIncremental, Display, "      printed `%s`", Assert->Printed.AsCString());
		}
		for (const uLang::CUTF8String& Use : Assert->Uses)
		{
			UE_LOGF(LogVerseTestIncremental, Display, "      tracked %s", Use.AsCString());
		}
		for (const uLang::CUTF8String& Error : Assert->Errors)
		{
			UE_LOGF(LogVerseTestIncremental, Display, "      %s", Error.AsCString());
		}
		for (const uLang::CUTF8String& NotHandled : Assert->NotHandled)
		{
			UE_LOGF(LogVerseTestIncremental, Display, "      %s", NotHandled.AsCString());
		}
	}

	// One line of a results file: an assert, whether each side ran it and passed, whether the two agree, and the reason of its
	// entry of the override file, `-` with none. With bRepeatedLine the two agree once a line Legacy repeats is taken as one,
	// and the queries pass as Legacy does.
	static void AppendAssertResult(FString* OutResults, const FTestAssertResult& Assert, const FTestAssertResult* LegacyAssert, const FTestAssertResult* QueryAssert, bool bSame, bool bRepeatedLine = false)
	{
		if (OutResults == nullptr)
		{
			return;
		}
		const auto Describe = [](const FTestAssertResult* Side) { return Side == nullptr ? TEXT("-") : Side->bPassed ? TEXT("1") : TEXT("0"); };
		const EAssertOverrideReason Override = QueryAssert != nullptr ? QueryAssert->Override : EAssertOverrideReason::None;
		*OutResults += FString::Printf(TEXT("A\t%s\t%u\t%u\t%s\t%s\t%d\t%hs\n"), *ToFString(Assert.Macro.ToStringView()), Assert.Row + 1, Assert.Column + 1, Describe(LegacyAssert), Describe(bRepeatedLine ? LegacyAssert : QueryAssert),
			bSame || bRepeatedLine ? 1 : 0, Override == EAssertOverrideReason::None ? "-" : ToString(Override));
	}

	// The codes of the glitches, as an assert lists them
	static FString DescribeCodes(TConstArrayView<FGlitchRecord> Glitches)
	{
		FString Text;
		for (const FGlitchRecord& Glitch : Glitches)
		{
			Text += FString::Printf(TEXT("%s%u"), Text.IsEmpty() ? TEXT("") : TEXT(", "), VerseLegacy::GetDiagnosticInfo(static_cast<VerseLegacy::EDiagnostic>(Glitch.Id)).ReferenceCode);
		}
		return Text;
	}

	// Prints where the two runs of one script differ in what the parser decides, and returns how many places that is.
	// OutResults, if given, gets a line for the script and one for each assert.
	// OutSemantic is given if Legacy ran the script through semantic analysis. It counts the assert_semantic_error and
	// assert_valid asserts, which are not differences. One the two sides differ on is printed if bPrintSemantic. The script's
	// own glitches are not compared: Legacy's are those of the whole build.
	// An assert_valid that built on both sides, where the queries track a kind of use Legacy does not, is a difference.
	// An assert with a `phase` or `decided` entry of the override file passes if the queries pass it, and nothing else of it
	// is compared with Legacy. One with an `order` entry is compared as any other.
	// An assert_semantic_error that fails with the glitches Legacy has lists them in another order than that of their places:
	// an `order:` line is printed for it, with ScriptName, the line and the codes in that order.
	// NumQueriesOnlyGlitches counts the asserts of any kind where the queries report a glitch Legacy does not. Each is
	// printed if bPrintSemantic.
	static int32 CompareScript(const FTestScriptResult& Legacy, const FTestScriptResult& Queries, const FString& ScriptName, FString* OutResults, FSemanticCounts* OutSemantic, int32& NumQueriesOnlyGlitches,
		bool bPrintSemantic)
	{
		int32 NumMismatches = 0;

		if (OutResults != nullptr)
		{
			*OutResults += FString::Printf(TEXT("F\t%s\n"), *ToFString(Legacy.Path.ToStringView()));
		}

		if (OutSemantic == nullptr && !SameGlitches(Legacy.Glitches, Queries.Glitches))
		{
			++NumMismatches;
			UE_LOGF(LogVerseTestIncremental, Error, "  %s: the script's own glitches differ", Legacy.Path.AsCString());
			UE_LOGF(LogVerseTestIncremental, Display, "    Legacy: %ls", *DescribeGlitches(Legacy.Glitches));
			UE_LOGF(LogVerseTestIncremental, Display, "    Queries:%ls", *DescribeGlitches(Queries.Glitches));
		}

		// An entry of the override file can give the assert another macro
		const auto IsSameAssert = [](const FTestAssertResult& LegacyAssert, const FTestAssertResult& QueryAssert)
		{
			return LegacyAssert.Row == QueryAssert.Row
				&& (QueryAssert.Override != EAssertOverrideReason::None || (LegacyAssert.Column == QueryAssert.Column && LegacyAssert.Macro == QueryAssert.Macro));
		};
		const auto PrintMismatch = [&Legacy, &NumMismatches](const FTestAssertResult& Assert, const FTestAssertResult* LegacyAssert, const FTestAssertResult* QueryAssert)
		{
			++NumMismatches;
			UE_LOGF(LogVerseTestIncremental, Error, "  %s(%u,%u): %s differs", Legacy.Path.AsCString(), Assert.Row + 1, Assert.Column + 1, Assert.Macro.AsCString());
			PrintAssertSide(TEXT("Legacy: "), LegacyAssert);
			PrintAssertSide(TEXT("Queries:"), QueryAssert);
		};

		for (const FTestAssertResult& LegacyAssert : Legacy.Asserts)
		{
			const FTestAssertResult* QueryAssert = Queries.Asserts.FindByPredicate([&](const FTestAssertResult& Other) { return IsSameAssert(LegacyAssert, Other); });
			const bool bParser = IsParserAssert(LegacyAssert.Macro);
			const EAssertOverrideReason Override = QueryAssert != nullptr ? QueryAssert->Override : EAssertOverrideReason::None;
			const bool bNotCompared = Override == EAssertOverrideReason::Phase || Override == EAssertOverrideReason::Decided;
			const bool bSameGlitches = QueryAssert != nullptr
				&& LegacyAssert.Printed == QueryAssert->Printed
				&& SameGlitches(LegacyAssert.Glitches, QueryAssert->Glitches, /*bAnyOrder =*/!bParser);

			// A kind of use only the queries track, of an assert_valid that built on both sides: no part that is not handled
			// explains it
			const bool bQueriesOnlyUse = !bNotCompared && QueryAssert != nullptr && LegacyAssert.Glitches.IsEmpty() && QueryAssert->Glitches.IsEmpty()
				&& QueryAssert->Uses.ContainsByPredicate([&LegacyAssert](const uLang::CUTF8String& Use) { return !LegacyAssert.Uses.Contains(Use); });
			const bool bSame = bNotCompared ? QueryAssert->bPassed : bSameGlitches && LegacyAssert.bPassed == QueryAssert->bPassed && !bQueriesOnlyUse;
			bool bRepeatedLine = false;
			if (bParser ? !bSame : bQueriesOnlyUse)
			{
				PrintMismatch(LegacyAssert, &LegacyAssert, QueryAssert);
			}
			if (!bParser && OutSemantic != nullptr && (LegacyAssert.Macro == "assert_semantic_error" || LegacyAssert.Macro == "assert_valid"))
			{
				// A line Legacy repeats is taken as one on both sides: the queries then have the codes Legacy passes with
				if (!bSame && !bNotCompared && QueryAssert != nullptr && LegacyAssert.bPassed && LegacyAssert.Printed == QueryAssert->Printed)
				{
					const TArray<FGlitchRecord> LegacyGlitches = GetGlitchesWithoutRepeatedVarUse(LegacyAssert.Glitches);
					bRepeatedLine = LegacyGlitches.Num() != LegacyAssert.Glitches.Num()
						&& SameGlitches(LegacyGlitches, GetGlitchesWithoutRepeatedVarUse(QueryAssert->Glitches), /*bAnyOrder =*/true);
				}

				FSemanticAssertCounts& Counts = LegacyAssert.Macro == "assert_valid" ? OutSemantic->Valid : OutSemantic->Errors;
				const bool bPassed = (bSame && QueryAssert->bPassed) || bRepeatedLine;
				++Counts.NumLegacy;
				Counts.NumRun += QueryAssert != nullptr ? 1 : 0;
				Counts.NumPassed += bPassed ? 1 : 0;
				Counts.NumRepeatedLine += bRepeatedLine ? 1 : 0;
				OutSemantic->NumPassedNotHandled += bPassed && QueryAssert != nullptr && !QueryAssert->NotHandled.IsEmpty() ? 1 : 0;
				Counts.NumPassedByEntry += bPassed && bNotCompared ? 1 : 0;
				OutSemantic->NumOverridden[static_cast<int32>(Override)] += 1;
				OutSemantic->NumOverriddenPassed[static_cast<int32>(Override)] += bPassed ? 1 : 0;

				if (bNotCompared)
				{
					OutSemantic->NumValidMadeError += LegacyAssert.Macro == "assert_valid" && QueryAssert->Macro == "assert_semantic_error" ? 1 : 0;
					OutSemantic->NotCompared.Add(FString::Printf(TEXT("%hs: %s:%u: %hs: %hs"), ToString(Override), *ScriptName, LegacyAssert.Row + 1, QueryAssert->OverrideChange.AsCString(),
						bPassed ? "passes" : "does not pass"));
				}

				// The codes the script lists, by Legacy's pass, in another order than the queries report them in
				if (LegacyAssert.Macro == "assert_semantic_error" && !bNotCompared && bSameGlitches && LegacyAssert.bPassed && !QueryAssert->bPassed)
				{
					++OutSemantic->NumOtherOrder;
					UE_LOGF(LogVerseTestIncremental, Display, "  order: %ls:%u: %ls", *ScriptName, LegacyAssert.Row + 1, *DescribeCodes(QueryAssert->Glitches));
				}
				if (bPrintSemantic && bRepeatedLine)
				{
					UE_LOGF(LogVerseTestIncremental, Display, "  %s(%u,%u): %s: passes with a 3552 that Legacy repeats taken as one line", Legacy.Path.AsCString(), LegacyAssert.Row + 1, LegacyAssert.Column + 1, LegacyAssert.Macro.AsCString());
				}
				if (bPrintSemantic && !bPassed)
				{
					UE_LOGF(LogVerseTestIncremental, Display, "  %s(%u,%u): %s%hs%hs", Legacy.Path.AsCString(), LegacyAssert.Row + 1, LegacyAssert.Column + 1, LegacyAssert.Macro.AsCString(),
						Override == EAssertOverrideReason::None ? "" : ", with an entry of the override file: ", ToString(Override));
					PrintAssertSide(TEXT("Legacy: "), &LegacyAssert);
					PrintAssertSide(TEXT("Queries:"), QueryAssert);
				}
			}

			// What the queries report that Legacy does not, or of an assert that is not compared with Legacy and does not
			// pass, that its new line does not list
			const TArray<FGlitchRecord> QueriesOnly = QueryAssert == nullptr ? TArray<FGlitchRecord>()
				: bNotCompared ? QueryAssert->Unlisted.ToArray()
				: GetGlitchesNotIn(QueryAssert->Glitches, LegacyAssert.Glitches);
			if (!QueriesOnly.IsEmpty())
			{
				++NumQueriesOnlyGlitches;
				if (bPrintSemantic)
				{
					UE_LOGF(LogVerseTestIncremental, Error, "  %s(%u,%u): %s: %hs%ls", Legacy.Path.AsCString(), LegacyAssert.Row + 1, LegacyAssert.Column + 1, LegacyAssert.Macro.AsCString(),
						bNotCompared ? "the queries report, and the new line of its entry of the override file does not list," : "only the queries report", *DescribeGlitches(QueriesOnly));
				}
			}
			AppendAssertResult(OutResults, LegacyAssert, &LegacyAssert, QueryAssert, bSame, bRepeatedLine);
		}
		for (const FTestAssertResult& QueryAssert : Queries.Asserts)
		{
			if (!Legacy.Asserts.ContainsByPredicate([&](const FTestAssertResult& Other) { return IsSameAssert(Other, QueryAssert); }))
			{
				PrintMismatch(QueryAssert, nullptr, &QueryAssert);
				AppendAssertResult(OutResults, QueryAssert, nullptr, &QueryAssert, /*bSame =*/false);
			}
		}
		return NumMismatches;
	}

	// The identifier dumps of the bodies of one script, compared. A body only Legacy has was not built by the queries.
	// Each line that is not the same is printed, or every line if bPrintAll. OutResults, if given, gets a line for each.
	// NumBodiesMoved counts the bodies that are not compared: an entry of the override file moves what the body has on the
	// assert's line, so the places of the two sides differ.
	static void CompareBodies(const FTestScriptResult& Legacy, const FTestScriptResult& Queries, FString* OutResults, FIdentifierTotals& Totals, FIdentifierTotals& ExpressionTotals, int32& NumBodiesNotBuilt,
		int32& NumBodiesMoved, bool bPrintAll)
	{
		// The assert of the queries at Row, if it has an entry of the override file
		const auto FindOverridden = [&Queries](uint32 Row)
		{
			return Queries.Asserts.FindByPredicate([Row](const FTestAssertResult& Assert) { return Assert.Row == Row && Assert.Override != EAssertOverrideReason::None; });
		};
		const auto IsSameBody = [&FindOverridden](const FTestBodyIdentifiers& LegacyBody, const FTestBodyIdentifiers& QueryBody)
		{
			return LegacyBody.Row == QueryBody.Row && (FindOverridden(QueryBody.Row) != nullptr || (LegacyBody.Column == QueryBody.Column && LegacyBody.Macro == QueryBody.Macro));
		};
		const auto IsMoved = [&FindOverridden](const FTestBodyIdentifiers& Body)
		{
			const FTestAssertResult* Assert = FindOverridden(Body.Row);
			return Assert != nullptr && Assert->bOverrideMovesBody;
		};
		const auto CompareLines = [&Legacy, &Totals, &ExpressionTotals, OutResults, bPrintAll](const FTestBodyIdentifiers* LegacyBody, const FTestBodyIdentifiers* QueryBody)
		{
			TArray<FPlacedIdentifier> LegacyIdentifiers;
			TArray<FPlacedIdentifier> QueryIdentifiers;
			for (const FIdentifierLine& Line : LegacyBody != nullptr ? LegacyBody->Lines : TArray<FIdentifierLine>())
			{
				LegacyIdentifiers.Add(FPlacedIdentifier{Legacy.Path, Line});
			}
			for (const FIdentifierLine& Line : QueryBody != nullptr ? QueryBody->Lines : TArray<FIdentifierLine>())
			{
				QueryIdentifiers.Add(FPlacedIdentifier{Legacy.Path, Line});
			}
			// What the legacy side reports of the body's assert
			TArray<FGlitchPlace> LegacyGlitches;
			const FTestAssertResult* LegacyAssert = LegacyBody == nullptr ? nullptr
				: Legacy.Asserts.FindByPredicate([LegacyBody](const FTestAssertResult& Assert) { return Assert.Row == LegacyBody->Row && Assert.Column == LegacyBody->Column && Assert.Macro == LegacyBody->Macro; });
			for (const FGlitchRecord& Glitch : LegacyAssert != nullptr ? LegacyAssert->Glitches : TArray<FGlitchRecord>())
			{
				LegacyGlitches.Add(FGlitchPlace{Legacy.Path, static_cast<int32>(Glitch.BeginRow) + 1, static_cast<int32>(Glitch.BeginColumn) + 1, static_cast<int32>(Glitch.EndRow) + 1, static_cast<int32>(Glitch.EndColumn) + 1});
			}
			CompareIdentifiers(LegacyIdentifiers, QueryIdentifiers, LegacyGlitches, Totals, ExpressionTotals,
				[&Legacy, OutResults, bPrintAll](const char* Outcome, const FPlacedIdentifier& Identifier, const uLang::CUTF8String& LegacyResolution, const uLang::CUTF8String& QueriesResolution)
			{
				if (bPrintAll || (FCStringAnsi::Strcmp(Outcome, "same") != 0 && FCStringAnsi::Strcmp(Outcome, "not handled") != 0))
				{
					UE_LOGF(LogVerseTestIncremental, Display, "  %s(%d,%d): %-12s  %s", Legacy.Path.AsCString(), Identifier.Line.Row, Identifier.Line.Column, Outcome,
						DescribeIdentifier(Identifier, LegacyResolution, QueriesResolution).AsCString());
				}
				if (OutResults != nullptr)
				{
					*OutResults += FString::Printf(TEXT("%s\t%d\t%d\t%s\t%s\t%s\t%hs\n"), Identifier.Line.Kind == EIdentifierLineKind::Expression ? TEXT("E") : TEXT("I"), Identifier.Line.Row, Identifier.Line.Column,
						*ToFString(Identifier.Line.Text.ToStringView()), *ToFString(LegacyResolution), *ToFString(QueriesResolution), Outcome);
				}
			});
		};

		for (const FTestBodyIdentifiers& LegacyBody : Legacy.Bodies)
		{
			const FTestBodyIdentifiers* QueryBody = Queries.Bodies.FindByPredicate([&](const FTestBodyIdentifiers& Other) { return IsSameBody(LegacyBody, Other); });
			if (QueryBody == nullptr)
			{
				++NumBodiesNotBuilt;
			}
			else if (IsMoved(*QueryBody))
			{
				++NumBodiesMoved;
			}
			else
			{
				CompareLines(&LegacyBody, QueryBody);
			}
		}
		for (const FTestBodyIdentifiers& QueryBody : Queries.Bodies)
		{
			if (!IsMoved(QueryBody) && !Legacy.Bodies.ContainsByPredicate([&](const FTestBodyIdentifiers& Other) { return IsSameBody(Other, QueryBody); }))
			{
				CompareLines(nullptr, &QueryBody);
			}
		}
	}

	// Runs .versetest files with the Legacy test runner and through the queries, and reports each assert the parser
	// decides that the two do not agree on. If ResultsPath is not empty, what every assert did is written there.
	// If bSema, both also run semantic analysis, and the assert_semantic_error and assert_valid asserts are counted for each
	// script. For a single script each one that does not pass is printed.
	// The asserts where the queries report a glitch Legacy does not are counted, and printed for a single script.
	// If bIdentifiers, which needs bSema, both also dump the identifiers of the body of each assert_valid and
	// assert_semantic_error the queries can build, and the lines are compared.
	// The queries read each script with the lines the override file gives it: `AssertOverrides.txt` beside the open project's
	// file, whose entries name a script by its path under the directory of the mainline runner's tests. An entry that is
	// malformed, that does not fit its script, or whose script is under Path and did not run is an error.
	void TestCompare(const FString& Path, const FString& ResultsPath, bool bSema, bool bIdentifiers)
	{
		uLang::CUTF8String FullPath;
		if (!FindTests(Path, TEXT("testcompare [-sema] [-idents] [-results=<file>] <file or directory>"), FullPath))
		{
			return;
		}

		const FString TestsDirectory = (RootDirectory / TEXT("Engine/Source/Programs/VerseTestScriptCmd/Tests/")).Replace(TEXT("\\"), TEXT("/"));
		const uLang::CUTF8String OverridesPath = uLang::CUTF8String("%sAssertOverrides.txt", uLang::CUTF8String(uLang::FilePathUtils::GetDirectory(ProjectFilePath, /*bIncludeDirEndSlash =*/true)).AsCString());

		TArray<FTestScriptResult> LegacyResults;
		bTestFailed |= !VerseLegacy::RunTestScripts(ProjectFilePath, FullPath, /*bVerbose =*/false, /*bParseOnly =*/!bSema, bIdentifiers, &LegacyResults);

		const FQueryCounters QueriesBefore = StartCountingQueries();
		const FFileSystemCounters FileSystemBefore = FileSystem->GetCounters();
		BeginQuerySession();

		// The packages the asserts are analyzed against
		TLazyQueryHandle<FDesugaredProject> Environment;
		if (bSema)
		{
			Environment = QuerySession.RequestQuery(&DesugarProjectQuery, ProjectFilePath);
		}

		const TQueryHandle<FAssertOverrides> OverridesHandle = QuerySession.RequestQuery(&AssertOverridesQuery, OverridesPath);
		QuerySession.Execute(OverridesHandle);
		const FAssertOverrides* Overrides = OverridesHandle.Get();
		int32 NumOverrideErrors = Overrides->Glitches.Num();
		for (const FGlitchRecord& Glitch : Overrides->Glitches)
		{
			UE_LOGF(LogVerseTestIncremental, Error, "  %s(%u): %s", OverridesPath.AsCString(), Glitch.BeginRow + 1, Glitch.Message.AsCString());
		}

		int32 NumAsserts = 0;
		int32 NumFailed = 0;
		int32 NumMismatches = 0;
		FSemanticCounts Semantic;
		int32 NumQueriesOnlyGlitches = 0;
		FIdentifierTotals Identifiers;
		FIdentifierTotals Expressions;
		int32 NumBodiesNotBuilt = 0;
		int32 NumBodiesMoved = 0;
		FString Results;
		TArray<FString> ScriptNames;
		for (const FTestScriptResult& Legacy : LegacyResults)
		{
			// The script as the entries of the override file name it, which the entries are matched to ignoring case
			const FString ScriptPath = ToFString(Legacy.Path.ToStringView()).Replace(TEXT("\\"), TEXT("/"));
			const FString ScriptName = ScriptPath.StartsWith(TestsDirectory, ESearchCase::IgnoreCase) ? ScriptPath.RightChop(TestsDirectory.Len()) : ScriptPath;
			ScriptNames.Add(ScriptName);

			const TQueryHandle<FAssertOverrides> ScriptOverrides = QuerySession.RequestQuery(&ScriptAssertOverridesQuery, OverridesHandle, ToUtf8String(ScriptName));
			const TQueryHandle<FTestScriptResult> Handle = QuerySession.RequestQuery(&TestScriptQuery, Legacy.Path, Environment, bIdentifiers, ScriptOverrides);
			QuerySession.Execute(Handle);
			const FTestScriptResult* Queries = Handle.Get();

			NumOverrideErrors += Queries->OverrideGlitches.Num();
			for (const FGlitchRecord& Glitch : Queries->OverrideGlitches)
			{
				UE_LOGF(LogVerseTestIncremental, Error, "  %s(%u): %s", Legacy.Path.AsCString(), Glitch.BeginRow + 1, Glitch.Message.AsCString());
			}

			for (const FTestAssertResult& Assert : Queries->Asserts)
			{
				if (IsParserAssert(Assert.Macro))
				{
					++NumAsserts;
					NumFailed += Assert.bPassed ? 0 : 1;
				}
			}

			FSemanticCounts ScriptSemantic;
			int32 NumScriptQueriesOnlyGlitches = 0;
			NumMismatches += CompareScript(Legacy, *Queries, ScriptName, ResultsPath.IsEmpty() ? nullptr : &Results, bSema ? &ScriptSemantic : nullptr, NumScriptQueriesOnlyGlitches,
				/*bPrintSemantic =*/LegacyResults.Num() == 1);
			if (ScriptSemantic.Errors.NumLegacy != 0)
			{
				UE_LOGF(LogVerseTestIncremental, Display, "  %s: %d of %d assert_semantic_error pass, %d not run by the queries",
					Legacy.Path.AsCString(), ScriptSemantic.Errors.NumPassed, ScriptSemantic.Errors.NumLegacy, ScriptSemantic.Errors.NumLegacy - ScriptSemantic.Errors.NumRun);
			}
			if (ScriptSemantic.Valid.NumPassed != ScriptSemantic.Valid.NumLegacy)
			{
				UE_LOGF(LogVerseTestIncremental, Display, "  %s: %d of %d assert_valid pass, %d not run by the queries",
					Legacy.Path.AsCString(), ScriptSemantic.Valid.NumPassed, ScriptSemantic.Valid.NumLegacy, ScriptSemantic.Valid.NumLegacy - ScriptSemantic.Valid.NumRun);
			}
			if (NumScriptQueriesOnlyGlitches != 0)
			{
				UE_LOGF(LogVerseTestIncremental, Error, "  %s: %d asserts where the queries report a glitch Legacy does not", Legacy.Path.AsCString(), NumScriptQueriesOnlyGlitches);
			}
			Semantic += ScriptSemantic;
			NumQueriesOnlyGlitches += NumScriptQueriesOnlyGlitches;

			if (bIdentifiers)
			{
				CompareBodies(Legacy, *Queries, ResultsPath.IsEmpty() ? nullptr : &Results, Identifiers, Expressions, NumBodiesNotBuilt, NumBodiesMoved, /*bPrintAll =*/LegacyResults.Num() == 1);
			}
		}

		// An entry for a script under the path that did not run
		const FString RunPath = ToFString(FullPath).Replace(TEXT("\\"), TEXT("/"));
		for (const FAssertOverride& Entry : Overrides->Entries)
		{
			const FString ScriptName = ToFString(Entry.Script.ToStringView());
			const FString ScriptPath = TestsDirectory + ScriptName;
			const bool bUnderPath = ScriptPath.Equals(RunPath, ESearchCase::IgnoreCase) || ScriptPath.StartsWith(RunPath.EndsWith(TEXT("/")) ? RunPath : RunPath + TEXT("/"), ESearchCase::IgnoreCase);
			if (bUnderPath && !ScriptNames.ContainsByPredicate([&ScriptName](const FString& Other) { return Other.Equals(ScriptName, ESearchCase::IgnoreCase); }))
			{
				++NumOverrideErrors;
				UE_LOGF(LogVerseTestIncremental, Error, "  %s: an entry of the override file is for line %d of %ls, which is no script that ran", OverridesPath.AsCString(), Entry.Line, *ScriptName);
			}
		}

		if (!ResultsPath.IsEmpty())
		{
			if (FFileHelper::SaveStringToFile(Results, *ResultsPath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
			{
				UE_LOGF(LogVerseTestIncremental, Display, "Results written to %ls", *ResultsPath);
			}
			else
			{
				UE_LOGF(LogVerseTestIncremental, Error, "Could not write the results to %ls", *ResultsPath);
				bTestFailed = true;
			}
		}

		if (!Semantic.NotCompared.IsEmpty())
		{
			UE_LOGF(LogVerseTestIncremental, Display, "Asserts with a `phase` or `decided` entry of the override file, which are not compared with Legacy:");
			for (const FString& Line : Semantic.NotCompared)
			{
				UE_LOGF(LogVerseTestIncremental, Display, "  %ls", *Line);
			}
		}

		UE_LOGF(LogVerseTestIncremental, Display, "Queries: %d asserts from %d files, %d failed.", NumAsserts, LegacyResults.Num(), NumFailed);
		PrintFileSystemCounters(FileSystem->GetCounters() - FileSystemBefore);
		PrintQueryCounters(QuerySession.GetQueryCounters() - QueriesBefore);
		UE_LOGF(LogVerseTestIncremental, Display, "%d differences between Legacy and the queries.", NumMismatches);
		UE_LOGF(LogVerseTestIncremental, Display, "%d asserts where the queries report a glitch Legacy does not.", NumQueriesOnlyGlitches);
		{
			const int32 Phase = static_cast<int32>(EAssertOverrideReason::Phase);
			const int32 Decided = static_cast<int32>(EAssertOverrideReason::Decided);
			const int32 Order = static_cast<int32>(EAssertOverrideReason::Order);
			UE_LOGF(LogVerseTestIncremental, Display, "%d asserts with an entry of the override file: phase %d (%d pass), decided %d (%d pass), order %d (%d pass); %d asserts need a new `order` entry; %d errors of the override file.",
				Semantic.NumOverridden[Phase] + Semantic.NumOverridden[Decided] + Semantic.NumOverridden[Order],
				Semantic.NumOverridden[Phase], Semantic.NumOverriddenPassed[Phase], Semantic.NumOverridden[Decided], Semantic.NumOverriddenPassed[Decided], Semantic.NumOverridden[Order], Semantic.NumOverriddenPassed[Order],
				Semantic.NumOtherOrder, NumOverrideErrors);
			UE_LOGF(LogVerseTestIncremental, Display, "%d asserts that are an assert_valid in their script are an assert_semantic_error by a `phase` or `decided` entry of the override file.",
				Semantic.NumValidMadeError);
		}
		if (bSema)
		{
			UE_LOGF(LogVerseTestIncremental, Display, "%d asserts that pass where Legacy reports the 3552 of a type variable in a `var` member more than once, with the same range and text, taken as one line.",
				Semantic.Errors.NumRepeatedLine + Semantic.Valid.NumRepeatedLine);
			UE_LOGF(LogVerseTestIncremental, Display, "%d asserts that pass have a part that is not handled (values in type positions, parameter defaults, block clauses, function bodies, compat constraints, super types, definition names, qualifiers, conflicts, dependencies, the checks of a function, of data, of a `using`, of a class, of a union, of an override, of the uses of a definition, data values, the operand of a `using`).", Semantic.NumPassedNotHandled);
			UE_LOGF(LogVerseTestIncremental, Display, "assert_semantic_error: %d of %d pass through the queries with the glitches Legacy has, %d not run by the queries; %d of the %d pass with the line of a `phase` or `decided` entry of the override file.",
				Semantic.Errors.NumPassed, Semantic.Errors.NumLegacy, Semantic.Errors.NumLegacy - Semantic.Errors.NumRun, Semantic.Errors.NumPassedByEntry, Semantic.Errors.NumPassed);
			UE_LOGF(LogVerseTestIncremental, Display, "assert_valid: %d of %d pass through the queries with the glitches Legacy has, %d not run by the queries; %d of the %d pass with the line of a `phase` or `decided` entry of the override file.",
				Semantic.Valid.NumPassed, Semantic.Valid.NumLegacy, Semantic.Valid.NumLegacy - Semantic.Valid.NumRun, Semantic.Valid.NumPassedByEntry, Semantic.Valid.NumPassed);
		}
		if (bIdentifiers)
		{
			UE_LOGF(LogVerseTestIncremental, Display, "idents: %s, %d bodies not built, %d bodies not compared with an entry of the override file that moves them",
				Identifiers.ToText(true).AsCString(), NumBodiesNotBuilt, NumBodiesMoved);
			UE_LOGF(LogVerseTestIncremental, Display, "exprs: %s", Expressions.ToText(true, false, true).AsCString());
			bTestFailed |= Identifiers.NumDifferent != 0 || Identifiers.NumLegacyOnly != 0 || Identifiers.NumQueriesOnly != 0;
			bTestFailed |= Expressions.NumDifferent != 0 || Expressions.NumLegacyOnly != 0 || Expressions.NumQueriesOnly != 0;
		}
		bTestFailed |= NumMismatches != 0 || NumFailed != 0 || NumQueriesOnlyGlitches != 0 || NumOverrideErrors != 0;
		bTestFailed |= Semantic.Errors.NumPassed != Semantic.Errors.NumLegacy || Semantic.Valid.NumPassed != Semantic.Valid.NumLegacy;
	}

	void Overlay(const FString& Path)
	{
		if (Path.IsEmpty())
		{
			FileSystem->ClearOverlay();
			UE_LOGF(LogVerseTestIncremental, Display, "No overlay");
			return;
		}
		if (ProjectFilePath.IsEmpty())
		{
			UE_LOGF(LogVerseTestIncremental, Display, "No project is open. Use `open <project>` first.");
			return;
		}

		const TArray<FString> SearchPaths = GetSearchPaths(Path);
		const FString* FoundPath = SearchPaths.FindByPredicate([](const FString& SearchPath) { return FPaths::DirectoryExists(SearchPath); });
		if (FoundPath == nullptr)
		{
			UE_LOGF(LogVerseTestIncremental, Display, "Could not find a directory for `%ls`. Looked for:", *Path);
			for (const FString& SearchPath : SearchPaths)
			{
				UE_LOGF(LogVerseTestIncremental, Display, "  %ls", *SearchPath);
			}
			return;
		}

		const uLang::CUTF8String BaseDirectory = uLang::FilePathUtils::GetDirectory(ProjectFilePath, /*bIncludeDirEndSlash =*/true);
		const uLang::CUTF8String OverlayDirectory = uLang::FilePathUtils::NormalizePath(ToUtf8String(*FoundPath / TEXT("")));
		FileSystem->SetOverlay(BaseDirectory, OverlayDirectory);
		UE_LOGF(LogVerseTestIncremental, Display, "Files under %s are read from %s when they exist there", BaseDirectory.AsCString(), OverlayDirectory.AsCString());
	}

	void Read(const FString& Path)
	{
		if (Path.IsEmpty())
		{
			UE_LOGF(LogVerseTestIncremental, Display, "Usage: read <path>");
			return;
		}

		// A missing file is still requested, so that the queries report it.
		const TArray<FString> SearchPaths = GetSearchPaths(Path);
		const FString* FoundPath = SearchPaths.FindByPredicate([](const FString& SearchPath) { return FPaths::FileExists(SearchPath); });
		const uLang::CUTF8String FullPath = uLang::FilePathUtils::NormalizePath(ToUtf8String(FoundPath != nullptr ? *FoundPath : SearchPaths[0]));

		const FQueryCounters QueriesBefore = StartCountingQueries();
		const FFileSystemCounters FileSystemBefore = FileSystem->GetCounters();
		BeginQuerySession();
		const TQueryHandle<FReadRecord> Handle = QuerySession.RequestQuery(&FSession::ReadQuery, FullPath);
		QuerySession.Execute(Handle);
		const FReadRecord* Record = Handle.Get();

		if (Record->bRead)
		{
			UE_LOGF(LogVerseTestIncremental, Display, "Read %d bytes from %s", Record->NumBytes, FullPath.AsCString());
		}
		else
		{
			UE_LOGF(LogVerseTestIncremental, Display, "Could not read `%s`", FullPath.AsCString());
		}
		PrintFileSystemCounters(FileSystem->GetCounters() - FileSystemBefore);
		PrintQueryCounters(QuerySession.GetQueryCounters() - QueriesBefore);
		UE_LOGF(LogVerseTestIncremental, Display, "  Content hash %ls", *LexToString(Record->ContentHash));
		UE_LOGF(LogVerseTestIncremental, Display, "  File data identity %ls", *LexToString(Record->ContentIdentity));
		UE_LOGF(LogVerseTestIncremental, Display, "  Handle identity %ls", *LexToString(Handle.Identity));
	}

	// AsCode of Type, which may make the types it asks about
	static void TypeTextQuery(IQueryContext& Context, TOutputHandle<FTypeText> OutHandle, TQueryHandle<FType> Type)
	{
		OutHandle.Finalize(FTypeText{IsCodeNotHandled(Context, Type) ? uLang::CUTF8String("not handled") : AsCode(Context, *Type.Get())});
	}

	static uLang::CUTF8String TypeText(const TQueryHandle<FType>& Type)
	{
		return GCurrentQuerySession->RequestQuery(&FSession::TypeTextQuery, Type).Get()->Text;
	}

	// An answer of Relation as `semacompare` lists it
	static uLang::CUTF8String MakeAnswer(ESubtype Answer, const FTypeRelationContext& Relation)
	{
		switch (Answer)
		{
		case ESubtype::Yes:
			return "yes";
		case ESubtype::No:
			return "no";
		case ESubtype::NotHandled:
		default:
			return uLang::CUTF8String("not handled: %s", Relation.NotHandled);
		}
	}

	// ClassType and the classes and interfaces it inherits from, each with the arguments of the instance it is reached through.
	// Those of a super type list that is not handled, and of a class that inherits from itself, are left out.
	static void AddInheritedClasses(FTypeRelationContext& Relation, const TQueryHandle<FType>& ClassType, TArray<TQueryHandle<FType>, TInlineAllocator<8>>& Classes,
		TArray<TQueryHandle<FDefinition>, TInlineAllocator<8>>& Path)
	{
		if (Classes.Contains(ClassType))
		{
			return;
		}
		Classes.Add(ClassType);

		const FClassType& Class = *ClassType.Get()->As<FClassType>();
		if (Class.Definition.Declaration.IsNullOrEmpty() || Path.Contains(Class.Definition.Declaration))
		{
			return;
		}
		const FSuperTypes& SuperTypes = *Relation.Context.Execute(SuperTypesQuery, Relation.Project, Class.Definition.Declaration).Get();
		if (SuperTypes.Kind == ESuperTypesKind::NotHandled)
		{
			return;
		}

		Path.Add(Class.Definition.Declaration);
		const auto Add = [&Relation, &Class, &Classes, &Path](const FSuperType& SuperType)
		{
			if (SuperType.Definition.Identity.IsZero())
			{
				return;
			}
			TQueryHandle<FType> Type = Class.bNegative ? SuperType.NegativeType : SuperType.PositiveType;
			if (!Class.TypeVariableSubstitutions.IsEmpty())
			{
				Type = Substitute(Relation, Type, Class.bNegative ? ETypePolarity::Negative : ETypePolarity::Positive, Class.TypeVariableSubstitutions);
			}
			if (!Type.IsNullOrEmpty() && GetNormalType(Type).Get()->IsA<FClassType>())
			{
				AddInheritedClasses(Relation, GetNormalType(Type), Classes, Path);
			}
		};
		Add(SuperTypes.SuperClass);
		for (const FSuperType& SuperInterface : SuperTypes.SuperInterfaces)
		{
			Add(SuperInterface);
		}
		Path.Pop(EAllowShrinking::No);
	}

	// Whether two types have, at one place of both, two instances of one parametric class, struct or interface with other
	// arguments, as the types themselves or among what two classes there inherit from: where a relation of the two comes to
	// such a pair. Read by `semacompare` of a relation whose answer is not the legacy compiler's; no relation reads it.
	static bool HasInstancePair(FTypeRelationContext& Relation, const TQueryHandle<FType>& Type1, const TQueryHandle<FType>& Type2, FTypePairs& Visited)
	{
		if (Type1.IsNullOrEmpty() || Type2.IsNullOrEmpty())
		{
			return false;
		}
		const TQueryHandle<FType> NormalType1 = GetNormalType(Type1);
		const TQueryHandle<FType> NormalType2 = GetNormalType(Type2);
		if (NormalType1 == NormalType2
			|| Visited.ContainsByPredicate([&NormalType1, &NormalType2](const FTypePair& Pair) { return Pair.Type1 == NormalType1 && Pair.Type2 == NormalType2; }))
		{
			return false;
		}
		Visited.Add(FTypePair{NormalType1, NormalType2});

		const auto HasPair = [&Relation, &Visited](const TQueryHandle<FType>& Part1, const TQueryHandle<FType>& Part2) { return HasInstancePair(Relation, Part1, Part2, Visited); };
		const FType& Normal1 = *NormalType1.Get();
		const FType& Normal2 = *NormalType2.Get();

		// A type variable: its bounds
		if (const FTypeVariableType* Variable1 = Normal1.As<FTypeVariableType>())
		{
			return HasPair(Variable1->NegativeType, NormalType2) || HasPair(Variable1->PositiveType, NormalType2);
		}
		if (const FTypeVariableType* Variable2 = Normal2.As<FTypeVariableType>())
		{
			return HasPair(NormalType1, Variable2->NegativeType) || HasPair(NormalType1, Variable2->PositiveType);
		}

		// A tuple against an array: each element against the array's
		const FTupleType* Tuple = Normal1.IsA<FTupleType>() ? Normal1.As<FTupleType>() : Normal2.As<FTupleType>();
		const FArrayType* Array = Normal1.IsA<FTupleType>() ? Normal2.As<FArrayType>() : Normal1.As<FArrayType>();
		if (Tuple != nullptr && Array != nullptr)
		{
			return Tuple->Elements.ContainsByPredicate([&HasPair, Array](const TQueryHandle<FType>& Element) { return HasPair(Element, Array->InnerType); });
		}
		if (Normal1.Kind != Normal2.Kind)
		{
			return false;
		}

		switch (Normal1.Kind)
		{
		case ETypeKind::Class:
		{
			TArray<TQueryHandle<FType>, TInlineAllocator<8>> Classes1;
			TArray<TQueryHandle<FType>, TInlineAllocator<8>> Classes2;
			TArray<TQueryHandle<FDefinition>, TInlineAllocator<8>> Path;
			AddInheritedClasses(Relation, NormalType1, Classes1, Path);
			AddInheritedClasses(Relation, NormalType2, Classes2, Path);
			for (const TQueryHandle<FType>& ClassType1 : Classes1)
			{
				const FClassType& Class1 = *ClassType1.Get()->As<FClassType>();
				for (const TQueryHandle<FType>& ClassType2 : Classes2)
				{
					const FClassType& Class2 = *ClassType2.Get()->As<FClassType>();
					if (!(Class1.Definition == Class2.Definition) || Class1.TypeVariableSubstitutions.Num() != Class2.TypeVariableSubstitutions.Num())
					{
						continue;
					}
					for (int32 Index = 0; Index < Class1.TypeVariableSubstitutions.Num(); ++Index)
					{
						if (Class1.TypeVariableSubstitutions[Index].NegativeType != Class2.TypeVariableSubstitutions[Index].NegativeType
							|| Class1.TypeVariableSubstitutions[Index].PositiveType != Class2.TypeVariableSubstitutions[Index].PositiveType)
						{
							return true;
						}
					}
				}
			}
			return false;
		}
		case ETypeKind::Option:
			return HasPair(Normal1.As<FOptionType>()->ValueType, Normal2.As<FOptionType>()->ValueType);
		case ETypeKind::Array:
			return HasPair(Normal1.As<FArrayType>()->InnerType, Normal2.As<FArrayType>()->InnerType);
		case ETypeKind::Generator:
			return HasPair(Normal1.As<FGeneratorType>()->InnerType, Normal2.As<FGeneratorType>()->InnerType);
		case ETypeKind::Map:
			return HasPair(Normal1.As<FMapType>()->KeyType, Normal2.As<FMapType>()->KeyType) || HasPair(Normal1.As<FMapType>()->ValueType, Normal2.As<FMapType>()->ValueType);
		case ETypeKind::Pointer:
			return HasPair(Normal1.As<FPointerType>()->NegativeValueType, Normal2.As<FPointerType>()->NegativeValueType)
				|| HasPair(Normal1.As<FPointerType>()->PositiveValueType, Normal2.As<FPointerType>()->PositiveValueType);
		case ETypeKind::Reference:
			return HasPair(Normal1.As<FReferenceType>()->NegativeValueType, Normal2.As<FReferenceType>()->NegativeValueType)
				|| HasPair(Normal1.As<FReferenceType>()->PositiveValueType, Normal2.As<FReferenceType>()->PositiveValueType);
		case ETypeKind::TypeType:
			return HasPair(Normal1.As<FTypeType>()->NegativeType, Normal2.As<FTypeType>()->NegativeType) || HasPair(Normal1.As<FTypeType>()->PositiveType, Normal2.As<FTypeType>()->PositiveType);
		case ETypeKind::Named:
			return Normal1.As<FNamedType>()->Name == Normal2.As<FNamedType>()->Name && HasPair(Normal1.As<FNamedType>()->ValueType, Normal2.As<FNamedType>()->ValueType);
		case ETypeKind::Function:
			return HasPair(Normal1.As<FFunctionType>()->ParamsType, Normal2.As<FFunctionType>()->ParamsType)
				|| HasPair(Normal1.As<FFunctionType>()->ReturnType, Normal2.As<FFunctionType>()->ReturnType);
		case ETypeKind::Tuple:
		{
			// The elements with no name by where they are, the named ones by their name
			const FTupleType& Tuple1 = *Normal1.As<FTupleType>();
			const FTupleType& Tuple2 = *Normal2.As<FTupleType>();
			for (int32 Index = 0; Index < FMath::Min(Tuple1.FirstNamedIndex, Tuple2.FirstNamedIndex); ++Index)
			{
				if (HasPair(Tuple1.Elements[Index], Tuple2.Elements[Index]))
				{
					return true;
				}
			}
			for (int32 Index1 = Tuple1.FirstNamedIndex; Index1 < Tuple1.Elements.Num(); ++Index1)
			{
				for (int32 Index2 = Tuple2.FirstNamedIndex; Index2 < Tuple2.Elements.Num(); ++Index2)
				{
					if (HasPair(Tuple1.Elements[Index1], Tuple2.Elements[Index2]))
					{
						return true;
					}
				}
			}
			return false;
		}
		case ETypeKind::Slot:
			// No output of a query has one
			checkNoEntry();
			return false;
		case ETypeKind::Unknown:
		case ETypeKind::False:
		case ETypeKind::True:
		case ETypeKind::Void:
		case ETypeKind::Any:
		case ETypeKind::Comparable:
		case ETypeKind::Logic:
		case ETypeKind::Int:
		case ETypeKind::Rational:
		case ETypeKind::Float:
		case ETypeKind::Char8:
		case ETypeKind::Char32:
		case ETypeKind::Path:
		case ETypeKind::Range:
		case ETypeKind::Module:
		case ETypeKind::Enumeration:
		case ETypeKind::Variable:
		case ETypeKind::Persistable:
		case ETypeKind::Union:
		case ETypeKind::Object:
		case ETypeKind::Alias:
		default:
			return false;
		}
	}

	static bool HasInstancePair(IQueryContext& Context, const TQueryHandle<FDesugaredProject>& Project, uint32 UploadedAtFNVersion, const TQueryHandle<FType>& Type1, const TQueryHandle<FType>& Type2)
	{
		FTypeRelationContext RelationContext{Context, Project, UploadedAtFNVersion};
		FTypePairs Visited;
		return HasInstancePair(RelationContext, Type1, Type2, Visited);
	}

	// The relations `semacompare` lists of two definitions: the first's type against the second's
	static void TypeRelationsTextQuery(IQueryContext& Context, TOutputHandle<FTypeRelationsText> OutHandle, TQueryHandle<FDesugaredProject> Project, uint32 UploadedAtFNVersion,
		TQueryHandle<FType> PositiveType1, TQueryHandle<FType> PositiveType2, TQueryHandle<FType> NegativeType2)
	{
		using FRelation = ESubtype(FTypeRelationContext&, const TQueryHandle<FType>&, const TQueryHandle<FType>&);
		const auto Relate = [&Context, &Project, UploadedAtFNVersion](FRelation* Relation, const TQueryHandle<FType>& Type1, const TQueryHandle<FType>& Type2)
		{
			FTypeRelationContext RelationContext{Context, Project, UploadedAtFNVersion};
			return MakeAnswer(Relation(RelationContext, Type1, Type2), RelationContext);
		};

		FTypeRelationsText Text;
		Text.Subtype = Relate(&::IsSubtype, PositiveType1, PositiveType2);
		Text.Supertype = Relate(&::IsSubtype, PositiveType2, PositiveType1);
		Text.Equivalent = Relate(&::IsEquivalent, PositiveType1, PositiveType2);
		Text.Matches = Relate(&::Matches, PositiveType1, NegativeType2);
		Text.bInstancePair = HasInstancePair(Context, Project, UploadedAtFNVersion, PositiveType1, PositiveType2);
		OutHandle.Finalize(MoveTemp(Text));
	}

	// The join and the meet `semacompare` lists of two definitions: of the first's type and the second's
	static void TypeJoinMeetTextQuery(IQueryContext& Context, TOutputHandle<FTypeJoinMeetText> OutHandle, TQueryHandle<FDesugaredProject> Project, uint32 UploadedAtFNVersion,
		TQueryHandle<FType> PositiveType1, TQueryHandle<FType> PositiveType2, TQueryHandle<FType> NegativeType1, TQueryHandle<FType> NegativeType2)
	{
		using FCombine = TQueryHandle<FType>(FTypeRelationContext&, const TQueryHandle<FType>&, const TQueryHandle<FType>&);
		const auto Combine = [&Context, &Project, UploadedAtFNVersion](FCombine* Function, const TQueryHandle<FType>& Type1, const TQueryHandle<FType>& Type2)
		{
			FTypeRelationContext RelationContext{Context, Project, UploadedAtFNVersion};
			const TQueryHandle<FType> Type = Function(RelationContext, Type1, Type2);
			if (Type.IsNullOrEmpty())
			{
				return uLang::CUTF8String("not handled: %s", RelationContext.NotHandled);
			}
			return DumpType(Type, true);
		};

		FTypeJoinMeetText Text;
		Text.Join = Combine(&::Join, PositiveType1, PositiveType2);
		Text.Meet = Combine(&::Meet, NegativeType1, NegativeType2);
		Text.bInstancePair = HasInstancePair(Context, Project, UploadedAtFNVersion, PositiveType1, PositiveType2);
		OutHandle.Finalize(MoveTemp(Text));
	}

	// Whether two types share no value, as `semacompare` lists it
	static void TypeDistinctTextQuery(IQueryContext& Context, TOutputHandle<FTypeText> OutHandle, TQueryHandle<FDesugaredProject> Project, uint32 UploadedAtFNVersion,
		TQueryHandle<FType> Type1, TQueryHandle<FType> Type2)
	{
		FTypeRelationContext RelationContext{Context, Project, UploadedAtFNVersion};
		const ESubtype Answer = AreDomainsDistinct(RelationContext, Type1, Type2);
		OutHandle.Finalize(FTypeText{MakeAnswer(Answer, RelationContext)});
	}

	// What Member, a member of a class, struct or interface, overrides
	static void MemberOverridesTextQuery(IQueryContext& Context, TOutputHandle<FMemberOverridesText> OutHandle, TQueryHandle<FDesugaredProject> Project, TQueryHandle<FDefinition> Member)
	{
		FMemberOverridesText Result;
		TQueryHandle<FDefinition> Overridden;
		Result.Kind = GetOverriddenDefinition(Context, Project, Member, Overridden);
		if (Result.Kind == EOverrideLinkKind::Overrides)
		{
			bool bHasKind = false;
			Result.Overridden = GetDefinitionText(Context, *Overridden.Get(), nullptr, true, bHasKind);
		}
		OutHandle.Finalize(MoveTemp(Result));
	}

	// What Member, a member of a class, struct, interface or enumeration, constrains
	static void MemberConstrainsTextQuery(IQueryContext& Context, TOutputHandle<FMemberConstrainsText> OutHandle, TQueryHandle<FDesugaredProject> Project, TQueryHandle<FDefinition> Member)
	{
		FMemberConstrainsText Result;
		const FConstrainedDefinition& Link = *Context.Execute(ConstrainedDefinitionQuery, Project, Member).Get();
		Result.Kind = Link.Kind;
		if (Link.Kind == EConstrainedDefinitionKind::Definition)
		{
			bool bHasKind = false;
			Result.Constrained = GetDefinitionText(Context, *Link.Definition.Get(), nullptr, true, bHasKind);
		}
		OutHandle.Finalize(MoveTemp(Result));
	}

	// Whether a lookup from the scope of Class finds what the class has of Name
	static void ClassLookupKindTextQuery(IQueryContext& Context, TOutputHandle<FClassLookupKindText> OutHandle, TQueryHandle<FDesugaredProject> Project, TQueryHandle<FDefinition> Class,
		uLang::CUTF8String Name)
	{
		OutHandle.Finalize(FClassLookupKindText{GetClassOverrideLookupKind(Context, Project, Class, Name)});
	}

	// What the functions of the compiler that take a context say Definition is, a member of the source
	static void DefinitionKindTextQuery(IQueryContext& Context, TOutputHandle<FDefinitionKindText> OutHandle, TQueryHandle<FDefinition> Definition)
	{
		const FDefinition& Declaration = *Definition.Get();

		FDefinitionKindText Result;
		Result.bHasKind = GetDefinitionKind(Context, Declaration, Result.Kind);

		EClassDefinitionKind ClassKind = EClassDefinitionKind::Class;
		if (GetClassMacroCall(Context, Declaration, ClassKind) != nullptr)
		{
			Result.ClassKind = ClassKind == EClassDefinitionKind::Struct ? "struct" : ClassKind == EClassDefinitionKind::Interface ? "interface" : "class";
		}

		Result.bScopedLevel = IsScopedLevelDefinition(Context, Declaration);
		OutHandle.Finalize(MoveTemp(Result));
	}

	static void ReadQuery(IQueryContext& Context, TOutputHandle<FReadRecord> OutHandle, uLang::CUTF8String Path)
	{
		FReadRecord Record;

		const TQueryHandleUntyped Contents = Context.ReadFile(Path);
		Record.ContentHash = Contents.GetContentHash();
		Record.ContentIdentity = Contents.Identity;
		if (!Contents.IsEmpty())
		{
			Record.bRead = true;
			Record.NumBytes = static_cast<int32>(Contents.GetBytes().GetSize());
		}

		OutHandle.Finalize(MoveTemp(Record));
	}

	// 1 - initial version
	// 2 - desugars through DesugarModuleQuery, on the layout queries instead of the legacy source project
	// 3 - reads a package's settings from their own handle
	// 4 - desugars through DesugarPackageQuery, which desugars a digest too
	// 5 - was DesugarProjectQuery. Desugars through the query that now has that name.
	// 6 - passes the build's dialect on
	// 7 - takes no settings: DesugarProjectQuery reads them from BuildSettingsQuery
	static constexpr uint32 DesugarReportQueryVersion = 7;

	// 1 - initial version
	static constexpr uint32 ReadQueryVersion = 1;

	// 1 - initial version
	// 2 - a type whose code is not handled is "not handled"
	static constexpr uint32 TypeTextQueryVersion = 2;

	// 1 - initial version
	// 2 - each answer says whether its relation went through two instances of one parametric class
	// 3 - no answer says so: whether the two types have two instances of one parametric type with other arguments at one place
	// 4 - a type variable is its bounds there
	static constexpr uint32 TypeRelationsTextQueryVersion = 4;

	// 1 - initial version
	// 2 - not handled where the join or the meet has an instance and one of the two is a function with a type variable in an
	//     argument of an instance
	// 3 - the join and the meet of every two types that have one; each says whether it went through two instances of one
	//     parametric class
	// 4 - neither says so: whether the two types have two instances of one parametric type with other arguments at one place
	// 5 - a type variable is its bounds there
	static constexpr uint32 TypeJoinMeetTextQueryVersion = 5;

	// 1 - initial version
	// 2 - says whether the relation went through two instances of one parametric class
	// 3 - the answer alone
	static constexpr uint32 TypeDistinctTextQueryVersion = 3;

	// 1 - initial version
	// 2 - the kind of the definition, and which of class, struct and interface it is
	static constexpr uint32 DefinitionKindTextQueryVersion = 2;

	// 1 - initial version
	static constexpr uint32 MemberOverridesTextQueryVersion = 1;

	// 1 - initial version
	static constexpr uint32 MemberConstrainsTextQueryVersion = 1;

	// 1 - initial version
	static constexpr uint32 ClassLookupKindTextQueryVersion = 1;

	static void RegisterQueries(IQuerySession& Session)
	{
		Session.RegisterQuery(&FSession::DesugarReportQuery, "DesugarReportQuery")
			.AddVersion(DesugarReportQueryVersion);

		Session.RegisterQuery(&FSession::ReadQuery, "ReadQuery")
			.AddVersion(ReadQueryVersion);

		Session.RegisterQuery(&FSession::TypeTextQuery, "TypeTextQuery")
			.AddVersion(TypeTextQueryVersion);

		FQueryRegistration& TypeRelationsText = Session.RegisterQuery(&FSession::TypeRelationsTextQuery, "TypeRelationsTextQuery")
			.AddVersion(TypeRelationsTextQueryVersion);
		AddTypeRelations(TypeRelationsText);
		AddTypeDeclarationWords(TypeRelationsText);

		FQueryRegistration& TypeJoinMeetText = Session.RegisterQuery(&FSession::TypeJoinMeetTextQuery, "TypeJoinMeetTextQuery")
			.AddVersion(TypeJoinMeetTextQueryVersion);
		AddTypeRelations(TypeJoinMeetText);
		AddTypeDeclarationWords(TypeJoinMeetText);

		FQueryRegistration& TypeDistinctText = Session.RegisterQuery(&FSession::TypeDistinctTextQuery, "TypeDistinctTextQuery")
			.AddVersion(TypeDistinctTextQueryVersion);
		AddTypeRelations(TypeDistinctText);
		AddTypeDeclarationWords(TypeDistinctText);

		FQueryRegistration& DefinitionKindText = Session.RegisterQuery(&FSession::DefinitionKindTextQuery, "DefinitionKindTextQuery")
			.AddVersion(DefinitionKindTextQueryVersion);
		AddAccessLevelAnalysis(DefinitionKindText);
		AddTypeDeclarationWords(DefinitionKindText);

		FQueryRegistration& MemberOverridesText = Session.RegisterQuery(&FSession::MemberOverridesTextQuery, "MemberOverridesTextQuery")
			.AddVersion(MemberOverridesTextQueryVersion);
		AddAccessLevelAnalysis(MemberOverridesText);
		AddTypeDeclarationWords(MemberOverridesText);

		FQueryRegistration& MemberConstrainsText = Session.RegisterQuery(&FSession::MemberConstrainsTextQuery, "MemberConstrainsTextQuery")
			.AddVersion(MemberConstrainsTextQueryVersion);
		AddAccessLevelAnalysis(MemberConstrainsText);
		AddTypeDeclarationWords(MemberConstrainsText);

		Session.RegisterQuery(&FSession::ClassLookupKindTextQuery, "ClassLookupKindTextQuery")
			.AddVersion(ClassLookupKindTextQueryVersion);
	}
	static inline const FQueryRegistrar QueryRegistrar{&FSession::RegisterQueries};

	// The session's totals now. `queries` lists what is counted from here on.
	FQueryCounters StartCountingQueries()
	{
		QueriesByNameBefore = QuerySession.GetQueryCountersByName();
		return QuerySession.GetQueryCounters();
	}

	// The counters of the `Queries:` line of the last command that printed one, for each query that has any
	void PrintQueriesByName() const
	{
		TArray<FNamedQueryCounters> Queries;
		int32 BeforeIndex = 0;
		for (FNamedQueryCounters Query : QuerySession.GetQueryCountersByName())
		{
			// Both are in order of name, and a query that was counted before is counted now
			if (BeforeIndex < QueriesByNameBefore.Num() && FCStringAnsi::Strcmp(QueriesByNameBefore[BeforeIndex].Name, Query.Name) == 0)
			{
				Query.Counters = Query.Counters - QueriesByNameBefore[BeforeIndex].Counters;
				++BeforeIndex;
			}

			const FQueryCounters& Counters = Query.Counters;
			if (Counters.NumRun != 0 || Counters.NumRevalidated != 0 || Counters.NumReusedFinished != 0 || Counters.NumReusedInProgress != 0)
			{
				Queries.Add(Query);
			}
		}
		check(BeforeIndex == QueriesByNameBefore.Num());

		if (Queries.IsEmpty())
		{
			UE_LOGF(LogVerseTestIncremental, Display, "The last command requested no query.");
			return;
		}

		// Most runs first, then most checks; those with the same of both stay in order of name
		Queries.StableSort([](const FNamedQueryCounters& A, const FNamedQueryCounters& B)
		{
			return A.Counters.NumRun != B.Counters.NumRun ? A.Counters.NumRun > B.Counters.NumRun : A.Counters.NumRevalidated > B.Counters.NumRevalidated;
		});

		UE_LOGF(LogVerseTestIncremental, Display, "     Run   Checked  Reused finished  Reused in progress  Handles read  Handles made  Query");
		for (const FNamedQueryCounters& Query : Queries)
		{
			UE_LOGF(LogVerseTestIncremental, Display, "%8llu  %8llu  %15llu  %18llu  %12llu  %12llu  %hs",
				Query.Counters.NumRun, Query.Counters.NumRevalidated, Query.Counters.NumReusedFinished, Query.Counters.NumReusedInProgress, Query.Counters.NumOpened,
				Query.Counters.NumCreated, Query.Name);
		}
	}

	static void PrintQueryCounters(const FQueryCounters& Counters)
	{
		UE_LOGF(LogVerseTestIncremental, Display, "  Queries: %llu run, %llu reused after checking what they opened, %llu requests reused a finished result, %llu reused one in progress",
			Counters.NumRun, Counters.NumRevalidated, Counters.NumReusedFinished, Counters.NumReusedInProgress);
	}

	static void PrintBuild(const FBuildRecord& Record)
	{
		for (const FGlitchRecord& GlitchRecord : Record.Glitches)
		{
			const uLang::TSRef<VerseLegacy::SGlitch> Glitch = MakeGlitch(GlitchRecord);
			const uLang::CUTF8String Message = Glitch->AsFormattedString();
			if (Glitch->_Result.IsError())
			{
				UE_LOGF(LogVerseTestIncremental, Error, "  %s", Message.AsCString());
			}
			else
			{
				UE_LOGF(LogVerseTestIncremental, Warning, "  %s", Message.AsCString());
			}
		}

		UE_LOGF(LogVerseTestIncremental, Display, "  %s: %d error%s, %d warning%s",
			Record.bSucceeded ? "SUCCEEDED" : "FAILED",
			Record.NumErrors, Record.NumErrors == 1 ? "" : "s",
			Record.NumWarnings, Record.NumWarnings == 1 ? "" : "s");
		UE_LOGF(LogVerseTestIncremental, Display, "  Project: %d packages, %d source files", Record.NumPackages, Record.NumSnippets);
	}

	static void PrintFileSystemCounters(const FFileSystemCounters& Counters)
	{
		UE_LOGF(LogVerseTestIncremental, Display, "  File system: %llu file reads (%llu bytes), %llu directory scans, %llu existence checks",
			Counters.NumFileReads,
			Counters.NumBytesRead,
			Counters.NumDirectoryScans,
			Counters.NumExistenceChecks);
	}

	void PrintFiles() const
	{
		if (!BuildHost.LastProject)
		{
			UE_LOGF(LogVerseTestIncremental, Display, "Nothing has been built yet. Use `build` first.");
			return;
		}

		for (const VerseLegacy::CSourceProject::SPackage& Package : BuildHost.LastProject->_Packages)
		{
			UE_LOGF(LogVerseTestIncremental, Display, "%s  (%s, %d source files)",
				Package._Package->GetName().AsCString(),
				Package._Package->GetSettings()._VersePath.AsCString(),
				Package._Package->GetNumSnippets());
			Package._Package->_RootModule->VisitAll([](const VerseLegacy::CSourceModule& Module)
			{
				for (const uLang::TSRef<VerseLegacy::ISourceSnippet>& Snippet : Module._SourceSnippets)
				{
					UE_LOGF(LogVerseTestIncremental, Display, "  %s", Snippet->GetPath().AsCString());
				}
				return true;
			});
		}
	}

	// Semantic analysis of the open project by the Legacy compiler copy, which reads it from disk
	void BuildLegacy()
	{
		if (ProjectFilePath.IsEmpty())
		{
			UE_LOGF(LogVerseTestIncremental, Display, "No project is open. Use `open <project>` first.");
			return;
		}

		const FBuildRecord Record = LegacyBuild.Build(ProjectFilePath, MakeBuildSettings());
		bLegacyBuildFailed |= !Record.bSucceeded;
		PrintBuild(Record);
	}

	// Prints the Ast the Legacy analyzer left of one package of the last `legacybuild`, then the package's digest
	void PrintLegacyAst(const FString& PackageName)
	{
		if (!LegacyBuild.HasProgram())
		{
			UE_LOGF(LogVerseTestIncremental, Display, "Nothing has been built by the Legacy compiler yet. Use `legacybuild` first.");
			return;
		}

		uLang::CUTF8String Text;
		if (!LegacyBuild.PrintAst(ToUtf8String(PackageName), Text))
		{
			UE_LOGF(LogVerseTestIncremental, Display, "Usage: legacyast <package>, where package is one of:");
			for (const uLang::CUTF8String& Name : LegacyBuild.GetPackageNames())
			{
				UE_LOGF(LogVerseTestIncremental, Display, "  %s", Name.AsCString());
			}
			return;
		}

		TArray<FString> Lines;
		ToFString(Text).ParseIntoArrayLines(Lines);
		for (const FString& Line : Lines)
		{
			UE_LOGF(LogVerseTestIncremental, Display, "%ls", *Line);
		}

		// Last: the generator changes the program
		uLang::CUTF8String DigestText;
		TArray<FGlitchRecord> DigestGlitches;
		if (!LegacyBuild.PrintDigest(ToUtf8String(PackageName), DigestText, DigestGlitches))
		{
			UE_LOGF(LogVerseTestIncremental, Display, "No digest: the Legacy build has errors.");
			return;
		}
		UE_LOGF(LogVerseTestIncremental, Display, "Digest of %ls, unfiltered:", *PackageName);
		PrintDigestText(DigestText);
		for (const FGlitchRecord& Glitch : DigestGlitches)
		{
			UE_LOGF(LogVerseTestIncremental, Display, "  digest glitch: %s", MakeGlitchFact(Glitch).Text.AsCString());
		}
	}

	// A digest, line by line, empty lines too
	static void PrintDigestText(const uLang::CUTF8String& Text)
	{
		TArray<FString> Lines;
		ToFString(Text).ParseIntoArrayLines(Lines, /*bCullEmpty =*/false);
		for (const FString& Line : Lines)
		{
			UE_LOGF(LogVerseTestIncremental, Display, "  | %ls", *Line);
		}
	}

	void PrintStats() const
	{
		if (Builds.IsEmpty())
		{
			UE_LOGF(LogVerseTestIncremental, Display, "Nothing has been built yet. Use `build` first.");
			return;
		}

		UE_LOGF(LogVerseTestIncremental, Display, "Build  Result      Files     Reads       Bytes   Queries");
		for (int32 Index = 0; Index < Builds.Num(); ++Index)
		{
			const FBuildCommand& Build = Builds[Index];
			UE_LOGF(LogVerseTestIncremental, Display, "%5d  %-9s  %6d  %8llu  %10llu  %8llu",
				Index + 1,
				Build.Record.bSucceeded ? "succeeded" : "failed",
				Build.Record.NumSnippets,
				Build.FileSystem.NumFileReads,
				Build.FileSystem.NumBytesRead,
				Build.Queries.NumRun);
		}
	}

	static void PrintHelp()
	{
		UE_LOGF(LogVerseTestIncremental, Display, "Commands:");
		UE_LOGF(LogVerseTestIncremental, Display, "  open <project> Select the project to compile: a .vproject path, or the name of a test project.");
		UE_LOGF(LogVerseTestIncremental, Display, "                 With no argument, shows where it looks and lists the test projects.");
		UE_LOGF(LogVerseTestIncremental, Display, "  build [count]  Recreate the source project from disk and compile it, count times (default 1).");
		UE_LOGF(LogVerseTestIncremental, Display, "  desugar        Parse and desugar every source file through the queries, without compiling.");
		UE_LOGF(LogVerseTestIncremental, Display, "  sema <package> Analyze one package through the queries. Lists what each source file declares, the type of");
		UE_LOGF(LogVerseTestIncremental, Display, "                 each data definition, what its names resolve to, and the members of each module.");
		UE_LOGF(LogVerseTestIncremental, Display, "                 Then the unfiltered digest of the package, with `# not handled: <reason>` in place of");
		UE_LOGF(LogVerseTestIncremental, Display, "                 the lines of a definition the queries do not print yet.");
		UE_LOGF(LogVerseTestIncremental, Display, "  legacybuild    Analyze the project with the Legacy compiler copy, which reads it from disk:");
		UE_LOGF(LogVerseTestIncremental, Display, "                 no query runs and the overlay is not seen. What the queries are compared with.");
		UE_LOGF(LogVerseTestIncremental, Display, "  legacyast <package>");
		UE_LOGF(LogVerseTestIncremental, Display, "                 Print the Ast the Legacy analyzer left of one package of the last `legacybuild`, then the");
		UE_LOGF(LogVerseTestIncremental, Display, "                 unfiltered digest its generator makes of the package, if the build has no error.");
		UE_LOGF(LogVerseTestIncremental, Display, "  semacompare <package>");
		UE_LOGF(LogVerseTestIncremental, Display, "                 `sema`, then each fact of the package's data definitions next to what the Legacy analyzer");
		UE_LOGF(LogVerseTestIncremental, Display, "                 found in the last `legacybuild`: same, legacy only, or queries only.");
		UE_LOGF(LogVerseTestIncremental, Display, "                 Then the relations between the types of adjacent definitions and each line of the");
		UE_LOGF(LogVerseTestIncremental, Display, "                 identifier dump next to Legacy's: same, different, not handled, legacy only, or queries");
		UE_LOGF(LogVerseTestIncremental, Display, "                 only, each with a totals line of its own. Then each line of the digest next to Legacy's,");
		UE_LOGF(LogVerseTestIncremental, Display, "                 by the definition it is of and not by where it is, with a totals line of its own.");
		UE_LOGF(LogVerseTestIncremental, Display, "  read <path>    Read one file through the query based compiler.");
		UE_LOGF(LogVerseTestIncremental, Display, "  overlay [dir]  Read the project's files from dir where it has one at the same relative path.");
		UE_LOGF(LogVerseTestIncremental, Display, "                 With no argument, removes the overlay.");
		UE_LOGF(LogVerseTestIncremental, Display, "  test [-parse] <path>");
		UE_LOGF(LogVerseTestIncremental, Display, "                 Run a .versetest file, or every one under a directory, with the Legacy test runner.");
		UE_LOGF(LogVerseTestIncremental, Display, "                 Front end only. The tests compile against the packages of the open project.");
		UE_LOGF(LogVerseTestIncremental, Display, "                 With -parse, nothing is analyzed and only the asserts the parser alone decides are run.");
		UE_LOGF(LogVerseTestIncremental, Display, "  testcompare [-sema] [-idents] [-results=<file>] <path>");
		UE_LOGF(LogVerseTestIncremental, Display, "                 Run the same files as `test -parse`, with the Legacy test runner and through the queries,");
		UE_LOGF(LogVerseTestIncremental, Display, "                 and list each assert the two do not agree on.");
		UE_LOGF(LogVerseTestIncremental, Display, "                 With -sema, run them as `test` does, and also count the assert_semantic_error asserts that");
		UE_LOGF(LogVerseTestIncremental, Display, "                 pass through the queries with the glitches Legacy has. For one file, list those that do not.");
		UE_LOGF(LogVerseTestIncremental, Display, "                 The queries read each script with the lines `AssertOverrides.txt` of the open project gives it.");
		UE_LOGF(LogVerseTestIncremental, Display, "                 With -idents, as -sema, and also compare the identifier dump of the body of each assert_valid");
		UE_LOGF(LogVerseTestIncremental, Display, "                 and assert_semantic_error the queries can build. For one file, list every line.");
		UE_LOGF(LogVerseTestIncremental, Display, "                 With -results, also write what every assert did to that file, for Scripts/TestMatrix.py.");
		UE_LOGF(LogVerseTestIncremental, Display, "  files          List the packages and source files of the last build.");
		UE_LOGF(LogVerseTestIncremental, Display, "  stats          Show one line per build so far: result and file reads.");
		UE_LOGF(LogVerseTestIncremental, Display, "  queries        Show one line per query: the counts of the last `Queries:` line, by query.");
		UE_LOGF(LogVerseTestIncremental, Display, "  glitchtime [package]");
		UE_LOGF(LogVerseTestIncremental, Display, "                 Ask the queries for the glitches of every snippet of the package, or of every package,");
		UE_LOGF(LogVerseTestIncremental, Display, "                 and print the time and the query counts of each, then `memory`. For measuring.");
		UE_LOGF(LogVerseTestIncremental, Display, "  memory         Show what the query session holds: contents, handle entries and execution records.");
		UE_LOGF(LogVerseTestIncremental, Display, "  handles        Show the handle entries by the type of their value, then by the query that makes them.");
		UE_LOGF(LogVerseTestIncremental, Display, "  help           Show this list.");
		UE_LOGF(LogVerseTestIncremental, Display, "  exit           End the session.");
	}

	uLang::TSRef<FQueryFileSystem> FileSystem;

	// Lives as long as the host, so results survive between commands.
	FQuerySession QuerySession;

	// What the session had counted when the last command that prints a `Queries:` line began
	TArray<FNamedQueryCounters> QueriesByNameBefore;

	// What BuildQuery reaches through GCurrentBuildHost
	FBuildHost BuildHost;

	// Where a relative path is looked for, in this order. Empty if not found.
	FString TestProjectsDirectory;
	FString RootDirectory;
	FString LaunchDirectory;

	// Absolute path of the open project file.
	uLang::CUTF8String ProjectFilePath;

	TArray<FBuildCommand> Builds;
	bool bDesugarFailed = false;
	bool bTestFailed = false;

	// A `semacompare` had a line of a tally that is `different`, `legacy only` or `queries only`
	bool bSemaCompareFailed = false;

	// The Legacy compiler copy's last analysis of the open project
	FLegacyBuild LegacyBuild;
	bool bLegacyBuildFailed = false;

	// What the last `sema` found of each data definition
	TArray<FSemaFact> SemaFacts;

	// The identifier dump of the last `sema`
	TArray<FPlacedIdentifier> SemaIdentifiers;

	// The digest of the package of the last `sema`
	uLang::CUTF8String SemaDigest;

	// The modules whose names the last `sema` printed
	TArray<uLang::CUTF8String> SemaModulePaths;

	// The modules whose parts the last `sema` listed
	TArray<uLang::CUTF8String> SemaPartsPaths;
};

// The command line the trace is started from: with the VerseQuery channel unless -trace= names the channels. Each run
// writes a file of its own: the start time is added to the name. Without -tracefile or -tracehost the file is <project>_<start time>.utrace in the directory
// VerseQueryTraceView lists.
static FString MakeTraceCommandLine()
{
	FString CommandLine = FCommandLine::Get();

	FString Target;
	if (!FParse::Value(*CommandLine, TEXT("-tracefile="), Target) && !FParse::Value(*CommandLine, TEXT("-tracehost"), Target))
	{
		TArray<FString> Tokens;
		TArray<FString> Switches;
		FCommandLine::Parse(*CommandLine, Tokens, Switches);

		FString Name = TEXT("VerseTestIncremental");
		for (const FString& Token : Tokens)
		{
			if (!Token.EndsWith(TEXT(".exe")))
			{
				// The name of a test project can have a dot: Incremental.C
				Name = FPaths::GetCleanFilename(Token);
				Name.RemoveFromEnd(TEXT(".vproject"));
				break;
			}
		}

		const FString Directory = FPaths::ConvertRelativePathToFull(FPaths::Combine(FPaths::EngineDir(), TEXT("Programs/VerseTestIncremental/Saved/Traces")));
		CommandLine += FString::Printf(TEXT(" -tracefile=\"%s\""), *FPaths::Combine(Directory, Name + TEXT(".utrace")));
	}

	FString Channels;
	if (!FParse::Value(*CommandLine, TEXT("-trace="), Channels, false))
	{
		CommandLine += TEXT(" -trace=VerseQuery");
	}

	CommandLine += TEXT(" -tracefiletimestamps");
	return CommandLine;
}

static void PrintUsage()
{
	UE_LOGF(LogVerseTestIncremental, Display, "Usage: VerseTestIncremental [project] [-run=\"command;command;...\"] [-dialect=BPVerse] [-notrace]");
	UE_LOGF(LogVerseTestIncremental, Display, "");
	UE_LOGF(LogVerseTestIncremental, Display, "With -dialect=BPVerse, every package is compiled as BPVerse.");
	UE_LOGF(LogVerseTestIncremental, Display, "With -run, the commands are executed in order and the program exits. Without it, commands are read from");
	UE_LOGF(LogVerseTestIncremental, Display, "standard input until `exit`.");
	UE_LOGF(LogVerseTestIncremental, Display, "The executions of the queries are traced to a file for VerseQueryTraceView. With -notrace, they are not.");
}

AUTORTFM_DISABLE int main(int ArgC, char* ArgV[])
{
	FPlatformMisc::CacheLaunchDir();

	FCommandLine::Set(*FCommandLine::BuildFromArgV(nullptr, ArgC, ArgV, nullptr));

	GPrintLogCategory = false;
	GPrintLogVerbosity = false;
	GError = FPlatformOutputDevices::GetError();

	FOutputDeviceStdOutput StdOutput;
	GLog->AddOutputDevice(&StdOutput);

	ON_SCOPE_EXIT
	{
		GLog->RemoveOutputDevice(&StdOutput);

		if (!IsEngineExitRequested())
		{
			RequestEngineExit(TEXT("VerseTestIncremental completed"));
		}
	};

	// The query engine's events are written for VerseQueryTraceView unless -notrace is given
	const bool bTrace = !FParse::Param(FCommandLine::Get(), TEXT("notrace"));
	if (bTrace)
	{
		FTraceAuxiliary::Initialize(*MakeTraceCommandLine());
	}
	else
	{
		// Every channel is on until trace is initialized, and its events are then written for nothing
		UE::Trace::FChannel::ToggleAll(false);
	}
	ON_SCOPE_EXIT
	{
		if (bTrace && FTraceAuxiliary::IsConnected())
		{
			// The file is complete once the trace has closed
			FEventRef TraceClosedEvent(EEventMode::ManualReset);
			const FDelegateHandle TraceClosedHandle = FTraceAuxiliary::OnClosed.AddLambda([&TraceClosedEvent]() { TraceClosedEvent->Trigger(); });
			if (FTraceAuxiliary::Stop())
			{
				TraceClosedEvent->Wait();
			}
			FTraceAuxiliary::OnClosed.Remove(TraceClosedHandle);
		}
	};

	// The engine's allocator, as the engine gives the compiler
	uLang::SSystemParams SystemParams = {
		ULANG_API_VERSION,
		[](size_t NumBytes) -> void* { return FMemory::Malloc(NumBytes); },
		[](void* Memory, size_t NumBytes) -> void* { return FMemory::Realloc(Memory, NumBytes); },
		&FMemory::Free,
		&uLang::DefaultAssertHandler,
		&uLang::DefaultLogMessage,
	};
	uLang::Initialize(SystemParams);

	VerseLegacy::CommandLine::Init(ArgC, ArgV);

	bool bHasRunSwitch = false;
	FString Script;
	VerseLegacy::EVerseDialect Dialect = VerseLegacy::EVerseDialect::Standard;
	for (const uLang::CUTF8String& Switch : VerseLegacy::CommandLine::Get()._Switches)
	{
		uLang::CUTF8StringView Value;
		if (Switch == "help" || Switch == "?")
		{
			PrintUsage();
			return 0;
		}
		if (uLang::CmdLineUtils::ParseSwitchValue(Switch, "run", Value))
		{
			bHasRunSwitch = true;
			Script = ToFString(Value);
		}
		if (uLang::CmdLineUtils::ParseSwitchValue(Switch, "dialect", Value))
		{
			const uLang::TOptional<VerseLegacy::EVerseDialect> Parsed = VerseLegacy::ToVerseDialect(Value);
			if (!Parsed)
			{
				UE_LOGF(LogVerseTestIncremental, Display, "Unknown dialect `%ls`. Use Standard or BPVerse.", *ToFString(Value));
				return 1;
			}
			Dialect = *Parsed;
		}
	}

	BindRegisteredNessTypes();

	// The legacy compiler reads the console variable, and BuildSettingsQuery gives it to the queries. The host turns it on.
	IConsoleVariable& EnableUnions = GetEnableUnionsVariable();
	EnableUnions.Set(true);
	if (!EnableUnions.GetBool())
	{
		UE_LOGF(LogVerseTestIncremental, Display, "verse.EnableUnions is off. Only on is supported.");
		return 1;
	}

	// Every command compiles with what the runner of the test scripts turns on (RunTestScripts): reactive programming and
	// map removal. The engine's console variables are not in this program.
	const auto TurnOn = [](const TCHAR* Name, const TCHAR* Help)
	{
		IConsoleVariable* Variable = IConsoleManager::Get().FindConsoleVariable(Name);
		if (Variable == nullptr)
		{
			Variable = IConsoleManager::Get().RegisterConsoleVariable(Name, false, Help);
		}
		Variable->Set(true);
	};
	TurnOn(TEXT("verse.EnableReactiveProgramming"), TEXT("Whether reactive programming is available to every Verse program."));
	TurnOn(TEXT("verse.EnableMapRemoval"), TEXT("Whether `set M[K] : false` removes a key from a map."));

	FSession Session(Dialect);

	if (VerseLegacy::CommandLine::Get()._Tokens.Num() > 0)
	{
		if (!Session.Open(ToFString(VerseLegacy::CommandLine::Get()._Tokens[0])))
		{
			return 1;
		}
	}

	if (bHasRunSwitch)
	{
		// The exit code says whether every build and desugar succeeded.
		TArray<FString> Commands;
		Script.ParseIntoArray(Commands, TEXT(";"), /*InCullEmpty =*/true);
		for (const FString& Command : Commands)
		{
			const FString CommandText = Command.TrimStartAndEnd();
			if (CommandText.IsEmpty())
			{
				continue;
			}
			UE_LOGF(LogVerseTestIncremental, Display, "> %ls", *CommandText);
			if (!Session.Execute(CommandText))
			{
				break;
			}
		}
		return Session.HasFailure() ? 1 : 0;
	}

	UE_LOGF(LogVerseTestIncremental, Display, "VerseTestIncremental. Type `help` for the list of commands.");
	if (!Session.HasProject())
	{
		Session.PrintOpenHelp();
	}
	FString Line;
	while (ReadLine(Line))
	{
		if (!Session.Execute(Line))
		{
			break;
		}
	}
	return 0;
}

IMPLEMENT_MODULE(FDefaultModuleImpl, VerseTestIncremental)

// Routes operator new and delete to FMemory. Ness allocates with FMemory::Malloc and frees with delete.
REPLACEMENT_OPERATOR_NEW_AND_DELETE
TCHAR GInternalProjectName[64] = TEXT("VerseTestIncremental");
IMPLEMENT_FOREIGN_ENGINE_DIR()
