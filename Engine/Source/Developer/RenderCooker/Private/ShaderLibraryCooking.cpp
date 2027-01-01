// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "RenderCooker/ShaderLibraryCooking.h"

#include "Algo/AnyOf.h"
#include "Algo/BinarySearch.h"
#include "Algo/Find.h"
#include "Algo/Unique.h"
#include "Async/ParallelFor.h"
#include "Commandlets/AssetRegistryGenerator.h"
#include "CompactBinaryTCP.h"
#include "Compression/CompressedBuffer.h"
#include "Containers/Utf8String.h"
#include "Cooker/CookDirector.h"
#include "Cooker/CookOnTheFlyServerInterface.h"
#include "Cooker/CookPackageData.h"
#include "Cooker/CookPlatformManager.h"
#include "Cooker/CookRuntimeDependencyCache.h"
#include "Cooker/CookSavePackage.h"
#include "Cooker/CookSavePackageContext.h"
#include "Cooker/CookTypes.h"
#include "Cooker/IShaderRecompileRequest.h"
#include "CookOnTheFlyNetServer.h"
#include "Cooker/PackageTracker.h"
#include "CookOnTheSide/CookLog.h"
#include "CoreGlobals.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "Dom/JsonObject.h"
#include "GlobalShader.h"
#include "GlobalShaderMapCompiling.h"
#include "HAL/ConsoleManager.h"
#include "HAL/FileManager.h"
#include "HAL/LowLevelMemTracker.h"
#include "HAL/PlatformTime.h"
#include "Interfaces/IPluginManager.h"
#include "Interfaces/IShaderFormat.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "LayeredCookArtifactView.h"
#include "Misc/App.h"
#include "Misc/CommandLine.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/Optional.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "Misc/ScopeLock.h"
#include "PackageStoreWriter.h"
#include "PipelineCacheChunkDataGenerator.h"
#include "ProfilingDebugging/CountersTrace.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "RenderCooker/IShaderCookHost.h"
#include "RenderCooker/ShaderLibraryCookData.h"
#include "RenderCooker/ShaderLibraryCooker.h"
#include "RenderingThread.h"
#include "Serialization/CompactBinary.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "Serialization/CompactBinaryPackage.h"
#include "Serialization/CompactBinaryWriter.h"
#include "Serialization/PackageStore.h"
#include "Settings/ProjectPackagingSettings.h"
#include "ShaderCodeLibrary.h"
#include "ShaderCompileJobManager.h"
#include "ShaderCompilerCore.h"
#include "ShaderGenerationUtil.h"
#include "ShaderLibrary/ShaderCodeArchiveInternal.h"
#include "ShaderLibrary/ZenShaderLibraryFormat.h"
#include "ShaderLibraryChunkDataGenerator.h"
#include "ZenShaderLibrary.h"
#include "ZenStoreHttpClient.h"

using UE::Cook::FCookInternalsAccess;

namespace
{
// Process-cumulative decision counts; samples are emitted per library/read, not per package or shader.
TRACE_DECLARE_INT_COUNTER(ZenShaderLibraryOpQueries, TEXT("Cook/ZenShaders/LibraryOpQueries"));
TRACE_DECLARE_INT_COUNTER(ZenShaderLibraryOpReadFailures, TEXT("Cook/ZenShaders/LibraryOpReadFailures"));
TRACE_DECLARE_INT_COUNTER(ZenShaderAppendAttempts, TEXT("Cook/ZenShaders/AppendAttempts"));
TRACE_DECLARE_INT_COUNTER(ZenShaderAppendSucceeded, TEXT("Cook/ZenShaders/AppendSucceeded"));
TRACE_DECLARE_INT_COUNTER(ZenShaderAppendFailed, TEXT("Cook/ZenShaders/AppendFailed"));
TRACE_DECLARE_INT_COUNTER(ZenShaderPublicationInputHits, TEXT("Cook/ZenShaders/PublicationInputHits"));
TRACE_DECLARE_INT_COUNTER(ZenShaderPublicationInputMisses, TEXT("Cook/ZenShaders/PublicationInputMisses"));
TRACE_DECLARE_INT_COUNTER(ZenShaderBuildFailed, TEXT("Cook/ZenShaders/BuildFailed"));
TRACE_DECLARE_INT_COUNTER(ZenShaderRetireAttempts, TEXT("Cook/ZenShaders/RetireAttempts"));
TRACE_DECLARE_INT_COUNTER(ZenShaderRetireSucceeded, TEXT("Cook/ZenShaders/RetireSucceeded"));
TRACE_DECLARE_INT_COUNTER(ZenShaderRetireFailed, TEXT("Cook/ZenShaders/RetireFailed"));
TRACE_DECLARE_INT_COUNTER(ZenShaderDescriptionsReused, TEXT("Cook/ZenShaders/DescriptionsReused"));
TRACE_DECLARE_INT_COUNTER(ZenShaderDescriptionsQueuedForFetch, TEXT("Cook/ZenShaders/DescriptionsQueuedForFetch"));
}

// Include RHIShaderFormatDefinitions.inl only after all header includes; it defines some static variables,
// used by UpdateShaderCookingCVars.
#include "RHIShaderFormatDefinitions.inl"


bool bDisableShaderCompilationDuringCookOnTheFly = false;
static FAutoConsoleVariableRef CVarDisableShaderCompilationDuringCookOnTheFly(
	TEXT("Cook.OnTheFly.ShaderCompilationDisabled"),
	bDisableShaderCompilationDuringCookOnTheFly,
	TEXT("Controls whether shader compilation is disabled during cook on the fly\n"),
	ECVF_Default);

bool bAllowIncompleteShaderMapsDuringCookOnTheFly = false;
static FAutoConsoleVariableRef CVarAllowEmptyShaderMapsDuringCookOnTheFly(
	TEXT("Cook.OnTheFly.AllowIncompleteShadermaps"),
	bAllowIncompleteShaderMapsDuringCookOnTheFly,
	TEXT("Controls whether incomplete shader maps are processed during cook on the fly\n"),
	ECVF_Default);

static void GenerateAutogenShaderHeadersForAllShaderFormats(const TArray<ITargetPlatform*>& Platforms)
{
	for (const ITargetPlatform* Platform : Platforms)
	{
		TArray<FName> ShaderPlatformNameArray;
		Platform->GetAllTargetedShaderFormats(ShaderPlatformNameArray);

		for (const FName& ShaderPlatformName : ShaderPlatformNameArray)
		{
			FShaderCompileUtilities::GenerateBrdfHeaders(ShaderPlatformName);
		}
	}
}

static bool HasShaderFormats(const ITargetPlatform* TargetPlatform)
{
	TArray<FName> ShaderFormats;
	TargetPlatform->GetAllTargetedShaderFormats(ShaderFormats);
	return !ShaderFormats.IsEmpty();
}

static constexpr FStringView GShaderCookerName = TEXTVIEW("ShaderCooker");

UE::Cook::FShaderCooker& UE::Cook::FShaderCooker::Get(const FCookDirector& Cooker)
{
	return static_cast<FShaderCooker&>(*FCookInternalsAccess::FindArtifact(Cooker, GShaderCookerName));
}

FString UE::Cook::FShaderCooker::GetArtifactName() const
{
	return FString(GShaderCookerName);
}

bool UE::Cook::FShaderCooker::HasAsyncWork() const
{
	return GShaderCompileJobManager && GShaderCompileJobManager->IsCompiling();
}

int32 UE::Cook::FShaderCooker::GetNumRemainingAsyncJobs() const
{
	return GShaderCompileJobManager ? GShaderCompileJobManager->GetNumRemainingJobs() : 0;
}

void UE::Cook::FShaderCooker::ProcessAsyncResults(float TimeSlice)
{
	if (GShaderCompileJobManager)
	{
		GShaderCompileJobManager->ProcessAsyncResults(TimeSlice, false /* bBlockOnGlobalShaderCompletion */);
	}
}

void UE::Cook::FShaderCooker::OnMachineResourcesChanged(int32 NumCores, int32 NumCoresIncludingHyperthreads)
{
	if (GShaderCompileJobManager)
	{
		GShaderCompileJobManager->OnMachineResourcesChanged(NumCores, NumCoresIncludingHyperthreads);
	}
}

void UE::Cook::FShaderCooker::GetCookStats(FJsonObject& Stats) const
{
	if (GShaderCompileJobManager)
	{
		FShaderCompilerStats ShaderStats;
		GShaderCompileJobManager->GetLocalStats(ShaderStats);
		Stats.SetObjectField(TEXT("ShaderCompilerStats"), ShaderStats.ToJson());
	}
}

bool UE::Cook::FShaderCooker::IsMaterialShaderCompilationDisabled() const
{
	return EnumHasAnyFlags(FCookInternalsAccess::GetCookByTheBookOptions(Cooker).StartupOptions, ECookByTheBookOptions::NoMaterialShaderCompile);
}

bool UE::Cook::FShaderCooker::IsUsingShaderCodeLibrary() const
{
	const UProjectPackagingSettings* const PackagingSettings = GetDefault<UProjectPackagingSettings>();
	return Cooker.IsCoordinatorCookByTheBook() && AllowShaderCompiling() && PackagingSettings->bShareMaterialShaderCode;
}

bool UE::Cook::FShaderCooker::IsZenShaderTarget(const ITargetPlatform* TargetPlatform) const
{
	return bZenChunksShaderOutput && HasShaderFormats(TargetPlatform);
}

namespace UE::Cook
{

/** What the package writer committed for one package op. */
struct FCommittedPackageRecord
{
	FName PackageName;
	/** The hash of the package's shader description, or the no-description identity. */
	FIoHash DescriptionHash;
};

/** A member of a package library, decided from what the writer committed: no description is read for it. */
struct FShaderLibraryMember
{
	FName PackageName;
	FIoHash DescriptionHash;
	/** Unreferenced for a package that is not in this cook and stays in the library that already holds its shaders. */
	EPackageReferenceType Type = EPackageReferenceType::Unreferenced;
};

/** The oplog of one target, as shader libraries are read from it and published to it. */
class IShaderLibraryOplog
{
public:
	virtual ~IShaderLibraryOplog() = default;
	/**
	 * The ops with Keys, in their order: an empty object for a key that the oplog has no op for. Fields are the
	 * comma-separated names of the fields that the caller reads; an op may hold more. False when the read failed.
	 */
	virtual bool GetOps(TConstArrayView<FString> Keys, FStringView Fields, TArray<FCbObject>& OutOps) = 0;
	/** Passes the raw bytes of each attachment of RawHashes to Callback, in any order. */
	virtual void ReadAttachments(TConstArrayView<FIoHash> RawHashes,
		TFunctionRef<void(const FIoHash& RawHash, TIoStatusOr<FIoBuffer> Result)> Callback) = 0;
	/** Appends Op, which replaces the op that has its key. An op that holds its key alone retires the key. */
	virtual FIoStatus AppendOp(FCbPackage&& Op) = 0;
};

/** A Stage of the project's shaders as an index op lists it. */
struct FShaderLibraryIndexStage
{
	FString Name;
	/** INDEX_NONE for the Stage of a cook without chunks. */
	int32 ChunkId = INDEX_NONE;
};

/** What the index op of one shader format says about the package libraries of the base library. */
struct FShaderLibraryIndex
{
	FString BaseLibraryName;
	/** Sorted and distinct. */
	TArray<FString> Libraries;
	/** In the order that the inputs of the libraries hash. */
	TArray<FShaderLibraryIndexStage> Stages;
	uint32 ResourceHeaderSize = 0;
	/** What the listed libraries were published from. Zero while they are being published. */
	FIoHash InputHash;
};

/** A package whose shaders a published package library holds. */
struct FPublishedPackage
{
	FIoHash DescriptionHash;
	FString Library;

	/** Whether Library holds the stored shaders that the description with DescriptionHash names. */
	bool Holds(const FIoHash& InDescriptionHash, const FString& InLibrary) const
	{
		return DescriptionHash == InDescriptionHash && Library == InLibrary;
	}
};

/**
 * How far the project's package libraries have come in a cook. A later value implies the earlier ones, except
 * Primed, which only a cook that makes reuse decisions passes through. A read that fails returns to NotRead.
 */
enum class EPackageLibrariesPhase : uint8
{
	NotRead,
	/** What they published was read at the start of the cook, for the reuse decisions. */
	Primed,
	/** What they published is the input of the end of the cook. */
	Read,
	/** The cook reported which packages it references: PackageReferences is that of this cook. */
	PackagesCollected,
	/** The library state was built from the members' descriptions, unless bPopulationFailed. */
	StateBuilt,
};

/** Current selected cook's shader publication state; owned by FShaderLibraryCookArtifact. */
struct FZenShaderCookState
{
	struct FTarget
	{
		/** Opened by the first read, so set from EPackageLibrariesPhase::Primed on and when bGlobalPopulated. */
		TUniquePtr<IShaderLibraryOplog> Oplog;
		// Published library ops by key. One read from the store holds only the fields the cook asked for; one appended by this cook is whole.
		TMap<FString, FCbObject> PublishedOps;
		/** Keys of the published library ops whose metadata failed the read, until an op appended for the key has metadata that passes in the store. */
		TSet<FString> KeysPendingMetadataRepair;
		/** The published index op of the project's package libraries, by format. */
		TMap<FName, FShaderLibraryIndex> PublishedIndexes;
		/** The DLC that the cook is of, empty for a cook of the project. Set when Oplog is opened. */
		FString DlcName;
		/** What the package libraries of the project's base library hold, by format. */
		TMap<FName, TMap<FName, FPublishedPackage>> PublishedPackages;
		TMap<FName, FIoHash> AcceptedPackageDescriptions;
		// Successful diagnostic saves retain the committed output, not the captured description.
		TSet<FName> PackagesRetainedByWriter;
		struct FPackageReference
		{
			EPackageReferenceType Type = EPackageReferenceType::Unreferenced;
			bool bCurrent = false;
		};
		TMap<FName, FPackageReference> PackageReferences;
		TSet<FName> FailedCurrentPackages;
		TSet<FName> PackagesWithShaderMaps;
		EPackageLibrariesPhase PackageLibrariesPhase = EPackageLibrariesPhase::NotRead;
		/** The members of the project's package libraries by format and library, selected when the library state is built. */
		TMap<FName, TMap<FString, TArray<FShaderLibraryMember>>> MembersByFormat;
		struct FAvailableDescription
		{
			FIoHash Hash;
			FShaderLibraryCaptureOutput Capture;
		};
		TMap<FName, FAvailableDescription> AvailableDescriptions;
		TMap<FName, FShaderLibraryCaptureOutput> CommittedDescriptions;
		bool bGlobalPopulated = false;
		bool bPopulationFailed = false;
	};
	TMap<const ITargetPlatform*, FTarget> Targets;
};

FShaderLibraryCookArtifact::~FShaderLibraryCookArtifact() = default;

void FShaderLibraryCookArtifact::ResetZenShaderCookState(bool bZenShaderOutput)
{
	ZenShaderCookState.Reset();
	if (bZenShaderOutput)
	{
		ZenShaderCookState = MakeUnique<FZenShaderCookState>();
	}
}

FZenShaderCookState* FShaderLibraryCookArtifact::GetZenShaderCookState(const FCookDirector& Cooker)
{
	const FShaderLibraryCookArtifact* Artifact = FShaderCooker::Get(Cooker).ShaderLibraryArtifact;
	return Artifact ? Artifact->ZenShaderCookState.Get() : nullptr;
}

static void ApplyShaderLibraryCommitResult(FZenShaderCookState::FTarget& State,
	FName PackageName, ECookResult Result)
{
	if (Result == ECookResult::NotAttempted)
	{
		// Build-only commits have no accepted shader capture. Preserve only a prior
		// committed identity if its description/association actually survived the cook.
		State.PackageReferences.FindOrAdd(PackageName) = {};
	}
	else if (Result != ECookResult::Succeeded)
	{
		State.FailedCurrentPackages.Add(PackageName);
	}
}

static void RecordShaderLibrarySaveResult(FZenShaderCookState::FTarget& State,
	FName PackageName, const FIoHash& Expected, bool bRetainedByWriter)
{
	State.AcceptedPackageDescriptions.Remove(PackageName);
	State.PackagesRetainedByWriter.Remove(PackageName);
	if (!Expected.IsZero())
	{
		State.AcceptedPackageDescriptions.Add(PackageName, Expected);
	}
	else if (bRetainedByWriter)
	{
		State.PackagesRetainedByWriter.Add(PackageName);
	}
}

static FCbObject SerializeShaderLibraryDescription(FShaderLibraryCaptureOutput&& Capture);
static bool ParseShaderLibraryDescription(FCbObjectView Description, FShaderLibraryCaptureOutput& OutCapture);
static TArray<FShaderHash> GetShaderLibraryDescriptionMapHashes(const FShaderLibraryCaptureOutput& Capture);

static const FCbObject* FindShaderLibraryDescription(TConstArrayView<IPackageWriter::FCommitAttachmentInfo> Attachments)
{
	const FName Key(ShaderLibraryDescriptionAttachmentKey);
	const IPackageWriter::FCommitAttachmentInfo* Attachment = Attachments.FindByPredicate(
		[Key](const IPackageWriter::FCommitAttachmentInfo& Entry) { return Entry.Key == Key; });
	return Attachment ? &Attachment->Value : nullptr;
}

static void RemoveShaderLibraryDescription(TArray<IPackageWriter::FCommitAttachmentInfo, TInlineAllocator<1>>& Attachments)
{
	const FName Key(ShaderLibraryDescriptionAttachmentKey);
	Attachments.RemoveAll([Key](const IPackageWriter::FCommitAttachmentInfo& Entry) { return Entry.Key == Key; });
}

/** The layout WriteShaderLibraryDescription writes. The Schema cook setting names it and changes with it. */
static constexpr uint32 ShaderLibraryDescriptionVersion = 2;

/** One property of the shaders of a shader map, packed in slot order. */
struct FShaderDescriptionColumn
{
	TArray<uint8> Bytes;
	FMemoryWriter Ar{Bytes};
};

/**
 * A package that saves one shader map more than once describes it once, with the union of how its saves use each
 * shader. The result, and with it the description's hash, does not depend on the order of the saves.
 */
static void MergeShaderDescriptionUses(FShaderLibraryCapturedMap& Target, const FShaderLibraryCapturedMap& Other)
{
	checkf(Target.Uses.Num() == Other.Uses.Num(), TEXT("Two saves of one shader map describe the same shaders"));
	for (int32 Index = 0; Index < Target.Uses.Num(); ++Index)
	{
		FShaderLibraryShaderUse& Use = Target.Uses[Index];
		const FShaderLibraryShaderUse& OtherUse = Other.Uses[Index];
		Use.PipelineUsage |= OtherUse.PipelineUsage;
		AddShaderTypeHashes(Use.Types, OtherUse.Types);
		MergeShaderLibraryPlatformHash(Use.PlatformHash, OtherUse.PlatformHash);
	}
}

static void WriteShaderLibraryDescription(FCbWriter& Writer, FShaderLibraryCaptureOutput& Capture)
{
	TArray<FShaderLibraryCapturedMap>& Maps = Capture.Maps;
	auto LessMap = [](const FShaderLibraryCapturedMap& A, const FShaderLibraryCapturedMap& B)
	{
		const int32 LibraryCompare = A.LibraryName.Compare(B.LibraryName, ESearchCase::CaseSensitive);
		if (LibraryCompare != 0) { return LibraryCompare < 0; }
		const int32 FormatCompare = A.FormatName.ToString().Compare(B.FormatName.ToString(), ESearchCase::CaseSensitive);
		if (FormatCompare != 0) { return FormatCompare < 0; }
		if (A.ResourceHash != B.ResourceHash) { return A.ResourceHash < B.ResourceHash; }
		for (int32 Index = 0; Index < FMath::Min(A.Shaders.Num(), B.Shaders.Num()); ++Index)
		{
			const FShaderLibraryResourceDescriptor& Left = A.Shaders[Index];
			const FShaderLibraryResourceDescriptor& Right = B.Shaders[Index];
			if (Left.ShaderHash != Right.ShaderHash) { return Left.ShaderHash < Right.ShaderHash; }
			const int32 RawCompare = FMemory::Memcmp(Left.RawHash.GetBytes(), Right.RawHash.GetBytes(), 20);
			if (RawCompare != 0) { return RawCompare < 0; }
			if (Left.UncompressedSize != Right.UncompressedSize) { return Left.UncompressedSize < Right.UncompressedSize; }
			if (Left.CompressedSize != Right.CompressedSize) { return Left.CompressedSize < Right.CompressedSize; }
			if (Left.Frequency != Right.Frequency) { return Left.Frequency < Right.Frequency; }
		}
		return A.Shaders.Num() < B.Shaders.Num();
	};
	Maps.Sort(LessMap);
	TArray<FShaderLibraryCapturedMap*> Rows;
	for (FShaderLibraryCapturedMap& Map : Maps)
	{
		if (!Rows.IsEmpty() && !LessMap(*Rows.Last(), Map) && !LessMap(Map, *Rows.Last()))
		{
			MergeShaderDescriptionUses(*Rows.Last(), Map);
			continue;
		}
		Rows.Add(&Map);
	}
	Writer.BeginObject();
	Writer << "version" << ShaderLibraryDescriptionVersion;
	TStringBuilder<256> PackageName;
	Capture.PackageName.AppendString(PackageName);
	Writer << "package" << PackageName.ToView();
	Writer.BeginArray("maps");
	for (FShaderLibraryCapturedMap* Map : Rows)
	{
		checkf(Map->Uses.Num() == Map->Shaders.Num(), TEXT("A captured shader map has one use per shader"));
		FShaderDescriptionColumn Hashes, RawHashes, UncompressedSizes, CompressedSizes, Frequencies, Usages, Types, PlatformHashes;
		bool bAnyPlatformHash = false;
		for (int32 Index = 0; Index < Map->Shaders.Num(); ++Index)
		{
			FShaderLibraryResourceDescriptor& Shader = Map->Shaders[Index];
			FShaderLibraryShaderUse& Use = Map->Uses[Index];
			Hashes.Ar << Shader.ShaderHash.Hash;
			RawHashes.Ar << Shader.RawHash;
			UncompressedSizes.Ar << Shader.UncompressedSize;
			CompressedSizes.Ar << Shader.CompressedSize;
			Frequencies.Ar << Shader.Frequency;
			Usages.Ar << Use.PipelineUsage;
			uint16 NumTypes = IntCastChecked<uint16>(Use.Types.Num());
			Types.Ar << NumTypes;
			for (uint64& Type : Use.Types)
			{
				Types.Ar << Type;
			}
			PlatformHashes.Ar << Use.PlatformHash.Size;
			PlatformHashes.Ar.Serialize(Use.PlatformHash.Bytes, Use.PlatformHash.Size);
			bAnyPlatformHash |= Use.PlatformHash.IsKnown();
		}
		Writer.BeginObject();
		Writer << "library" << Map->LibraryName;
		Writer << "format" << Map->FormatName.ToString();
		Writer << "maphash" << Map->ResourceHash.Hash;
		Writer.AddBinary("hashes", MakeMemoryView(Hashes.Bytes));
		Writer.AddBinary("rawhashes", MakeMemoryView(RawHashes.Bytes));
		Writer.AddBinary("usizes", MakeMemoryView(UncompressedSizes.Bytes));
		Writer.AddBinary("csizes", MakeMemoryView(CompressedSizes.Bytes));
		Writer.AddBinary("frequencies", MakeMemoryView(Frequencies.Bytes));
		Writer.AddBinary("usages", MakeMemoryView(Usages.Bytes));
		// Per shader a count, then that many shader type hashes.
		Writer.AddBinary("types", MakeMemoryView(Types.Bytes));
		if (bAnyPlatformHash)
		{
			// Per shader a size, then that many bytes.
			Writer.AddBinary("platformhashes", MakeMemoryView(PlatformHashes.Bytes));
		}
		Writer.EndObject();
	}
	Writer.EndArray();
	Writer.EndObject();
}

static FCbObject SerializeShaderLibraryDescription(FShaderLibraryCaptureOutput&& Capture)
{
	FCbWriter Writer;
	WriteShaderLibraryDescription(Writer, Capture);
	return Writer.Save().AsObject();
}

/**
 * The identity committed by a package that saved no shader maps. Such a package has no description: its op
 * has no description field and nothing is stored for it. The same for every package. It tells an accepted
 * save without shader maps from a save that was not accepted, and is never published.
 */
static const FIoHash& GetNoShaderLibraryDescriptionHash()
{
	static const ANSICHAR Tag[] = "meta.shaderlibrary.description: no shader maps";
	static const FIoHash NoDescriptionHash = FIoHash::HashBuffer(Tag, sizeof(Tag) - 1);
	return NoDescriptionHash;
}

static bool ParseShaderLibraryDescription(FCbObjectView Description, FShaderLibraryCaptureOutput& OutCapture)
{
	OutCapture = FShaderLibraryCaptureOutput();
	if (Description["version"].AsUInt32() != ShaderLibraryDescriptionVersion)
	{
		return false;
	}
	FShaderLibraryCaptureOutput Capture;
	Capture.PackageName = FName(FString(Description["package"].AsString()));
	FCbFieldView MapsField = Description["maps"];
	if (!MapsField.IsArray())
	{
		return false;
	}
	for (FCbFieldView MapField : MapsField.AsArrayView())
	{
		if (!MapField.IsObject())
		{
			return false;
		}
		FCbObjectView MapObject = MapField.AsObjectView();
		FShaderLibraryCapturedMap Map;
		Map.LibraryName = FString(MapObject["library"].AsString());
		Map.FormatName = FName(FString(MapObject["format"].AsString()));
		Map.ResourceHash.Hash = MapObject["maphash"].AsUInt64();
		FMemoryReaderView Hashes(MapObject["hashes"].AsBinaryView());
		FMemoryReaderView RawHashes(MapObject["rawhashes"].AsBinaryView());
		FMemoryReaderView UncompressedSizes(MapObject["usizes"].AsBinaryView());
		FMemoryReaderView CompressedSizes(MapObject["csizes"].AsBinaryView());
		FMemoryReaderView Frequencies(MapObject["frequencies"].AsBinaryView());
		FMemoryReaderView Usages(MapObject["usages"].AsBinaryView());
		FMemoryReaderView Types(MapObject["types"].AsBinaryView());
		FCbFieldView PlatformHashesField = MapObject["platformhashes"];
		FMemoryReaderView PlatformHashes(PlatformHashesField.AsBinaryView());
		const int64 NumShaders = Hashes.TotalSize() / sizeof(uint64);
		if (Map.LibraryName.IsEmpty() || Map.FormatName.IsNone() || NumShaders == 0 || NumShaders > MAX_int32)
		{
			return false;
		}
		Map.Shaders.SetNum(static_cast<int32>(NumShaders));
		Map.Uses.SetNum(static_cast<int32>(NumShaders));
		for (int32 Index = 0; Index < Map.Shaders.Num(); ++Index)
		{
			FShaderLibraryResourceDescriptor& Shader = Map.Shaders[Index];
			FShaderLibraryShaderUse& Use = Map.Uses[Index];
			Hashes << Shader.ShaderHash.Hash;
			RawHashes << Shader.RawHash;
			UncompressedSizes << Shader.UncompressedSize;
			CompressedSizes << Shader.CompressedSize;
			Frequencies << Shader.Frequency;
			Usages << Use.PipelineUsage;
			uint16 NumTypes = 0;
			Types << NumTypes;
			for (int32 TypeIndex = 0; TypeIndex < NumTypes && !Types.IsError(); ++TypeIndex)
			{
				uint64 Type = 0;
				Types << Type;
				if (!Use.Types.IsEmpty() && Type <= Use.Types.Last())
				{
					return false;
				}
				Use.Types.Add(Type);
			}
			if (PlatformHashesField.HasValue())
			{
				PlatformHashes << Use.PlatformHash.Size;
				if (Use.PlatformHash.Size > FShaderLibraryPlatformHash::MaxSize)
				{
					return false;
				}
				PlatformHashes.Serialize(Use.PlatformHash.Bytes, Use.PlatformHash.Size);
			}
			if (Shader.RawHash.IsZero() || Shader.CompressedSize == 0 || Shader.Frequency >= SF_NumFrequencies)
			{
				return false;
			}
		}
		for (FMemoryReaderView* Column : { &Hashes, &RawHashes, &UncompressedSizes, &CompressedSizes, &Frequencies, &Usages, &Types, &PlatformHashes })
		{
			if (Column->IsError() || !Column->AtEnd())
			{
				return false;
			}
		}
		Capture.Maps.Add(MoveTemp(Map));
	}
	OutCapture = MoveTemp(Capture);
	return true;
}

static TArray<FShaderHash> GetShaderLibraryDescriptionMapHashes(const FShaderLibraryCaptureOutput& Capture)
{
	TArray<FShaderHash> Hashes;
	Hashes.Reserve(Capture.Maps.Num());
	for (const FShaderLibraryCapturedMap& Map : Capture.Maps)
	{
		Hashes.AddUnique(Map.ResourceHash);
	}
	return Hashes;
}

// A library the store does not hold answers not found and leaves its slot empty. Any other failure cannot prove
// absence and fails the read.
static bool TryGetPublishedShaderLibraryOps(TConstArrayView<TIoStatusOr<FCbObject>> Responses,
	TConstArrayView<FString> Keys, TArray<FCbObject>& OutOps)
{
	OutOps.Reset();
	if (Responses.Num() != Keys.Num()) { return false; }
	for (int32 Index = 0; Index < Keys.Num(); ++Index)
	{
		if (!Responses[Index].IsOk())
		{
			if (Responses[Index].Status().GetErrorCode() != EIoErrorCode::NotFound) { return false; }
			continue;
		}
		const FCbFieldView Entry = Responses[Index].ValueOrDie()["entry"];
		if (!Entry.IsObject() || !FString(Entry["key"].AsString()).Equals(Keys[Index], ESearchCase::CaseSensitive))
		{
			return false;
		}
	}
	OutOps.Reserve(Keys.Num());
	for (const TIoStatusOr<FCbObject>& Response : Responses)
	{
		OutOps.Add(Response.IsOk() ? Response.ValueOrDie()["entry"].AsObject() : FCbObject());
	}
	return true;
}

static void CollectPublishedShaderPackagePresence(FZenShaderCookState::FTarget& State,
	TConstArrayView<FPackageStoreEntryResource> Entries)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(ZenShaders::CollectPublishedPackageMapPresence);
	int32 NumPackagesWithShaderMaps = 0;
	for (const FPackageStoreEntryResource& Entry : Entries)
	{
		NumPackagesWithShaderMaps += !Entry.ShaderMapHashes.IsEmpty();
	}
	State.PackagesWithShaderMaps.Reset();
	State.PackagesWithShaderMaps.Reserve(NumPackagesWithShaderMaps);
	for (const FPackageStoreEntryResource& Entry : Entries)
	{
		if (!Entry.ShaderMapHashes.IsEmpty())
		{
			State.PackagesWithShaderMaps.Add(Entry.PackageName);
		}
	}
}

// The fields of a published library op that the cook reads back. type and version tell a live op from a key-only
// retirement, which is recognized by its field count.
static constexpr FStringView PublishedShaderLibraryOpFields = TEXTVIEW("key,type,version,metadata,build");
static constexpr FStringView PublishedPackageLibraryOpFields = TEXTVIEW("key,type,version,metadata,records,build");

/**
 * How the project's shaders are divided into library ops: one package library per enabled content plugin, named
 * <base library>/<plugin>, and <base library>/ for every other package. The Schema cook setting changes with it.
 */
static constexpr uint32 ShaderLibraryPublicationVersion = ZenShaderLibraryIndexOpVersion;

/** The op that lists, for one shader format, the package libraries and the order of their Stages. */
static constexpr FUtf8StringView ShaderLibraryIndexOpType = ZenShaderLibraryIndexOpType;
static constexpr FStringView PublishedShaderLibraryIndexOpFields = TEXTVIEW("key,type,version,base,libraries,stages,stagechunks,resourceheadersize,build");

/**
 * ShaderLibraryIndex-<format> for a cook of the project, ShaderLibraryIndex-<dlc>-<format> for a cook of DlcName: an
 * oplog can hold the index op of a project and of each of its DLCs. See ZenShaderLibraryIndexOpType.
 */
static FString MakeShaderLibraryIndexOpKey(FName FormatName, FStringView DlcName)
{
	TStringBuilder<128> Scope;
	if (!DlcName.IsEmpty())
	{
		Scope << DlcName << TEXT('-');
	}
	Scope << FormatName;
	return TEXT("ShaderLibraryIndex-") + FString(Scope.ToView()).ToLower();
}

/**
 * The package library of a package: <base>/<plugin> when the first segment of its name is an enabled content plugin,
 * else <base>/. Every package library has a slash in its name, so none has the name, and with it the chunk, of the
 * base library: that chunk is the index. bSplitByPlugin is false for a cook that publishes one package library.
 */
static FString MakePackageShaderLibraryName(const FString& BaseLibraryName, FName PackageName, bool bSplitByPlugin)
{
	if (bSplitByPlugin)
	{
		TStringBuilder<256> Path;
		PackageName.AppendString(Path);
		const FStringView Name = Path.ToView();
		int32 SegmentEnd = INDEX_NONE;
		if (Name.StartsWith(TEXT('/')) && Name.RightChop(1).FindChar(TEXT('/'), SegmentEnd))
		{
			const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindEnabledPlugin(Name.Mid(1, SegmentEnd));
			if (Plugin && Plugin->CanContainContent())
			{
				return BaseLibraryName + TEXT("/") + Plugin->GetName();
			}
		}
	}
	return BaseLibraryName + TEXT("/");
}

/** The plugin of a package library that MakePackageShaderLibraryName named; empty for <base>/. */
static FString GetPackageShaderLibraryPlugin(const FString& BaseLibraryName, const FString& PackageLibrary)
{
	return PackageLibrary.RightChop(BaseLibraryName.Len() + 1);
}

/** A DLC cook and a cook with an override name publish one package library. */
static bool SplitsShaderLibrariesByPlugin(const FCookDirector& Cooker)
{
	static const bool bNameOverridden = []()
		{
			FString OverrideName;
			return FParse::Value(FCommandLine::Get(), TEXT("OverrideShaderLibraryName="), OverrideName);
		}();
	return !Cooker.IsCookingDLC() && !bNameOverridden;
}

static bool IsLiveShaderLibraryOp(FCbObjectView Op)
{
	int32 FieldCount = 0;
	for (FCbFieldView Field : Op) { ++FieldCount; }
	return FieldCount > 1; // A retirement holds the key alone.
}

static FCbPackage MakeShaderLibraryRetirementOp(const FString& Key)
{
	FCbWriter Object;
	Object.BeginObject();
	Object << "key" << Key;
	Object.EndObject();
	FCbPackage Op;
	Op.SetObject(Object.Save().AsObject());
	return Op;
}

/**
 * The index op of FormatName. The runtime opens the base library by name: the op's chunk lists the package libraries.
 * The chunk is named in ChunkDirectory: see FZenShaderLibraryOutput::ChunkDirectory.
 */
static FCbPackage BuildShaderLibraryIndexOp(const FShaderLibraryIndex& Index, FName FormatName, FStringView DlcName, const FString& ChunkDirectory)
{
	FCbWriter Writer;
	Writer.BeginObject();
	Writer << "key" << MakeShaderLibraryIndexOpKey(FormatName, DlcName);
	Writer << "type" << ShaderLibraryIndexOpType;
	Writer << "version" << ShaderLibraryPublicationVersion;
	Writer << "base" << Index.BaseLibraryName;
	Writer << "format" << FormatName.ToString();
	Writer.BeginArray("libraries");
	for (const FString& Library : Index.Libraries) { Writer << Library; }
	Writer.EndArray();
	// The op keys of the libraries, for readers that select ops by key.
	Writer.BeginArray("keys");
	for (const FString& Library : Index.Libraries) { Writer << MakeZenShaderLibraryOpKey(Library, FormatName); }
	Writer.EndArray();
	Writer.BeginArray("stages");
	for (const FShaderLibraryIndexStage& Stage : Index.Stages) { Writer << Stage.Name; }
	Writer.EndArray();
	// Parallel to stages. The next cook removes the files of the Stages it no longer makes.
	Writer.BeginArray("stagechunks");
	for (const FShaderLibraryIndexStage& Stage : Index.Stages) { Writer << Stage.ChunkId; }
	Writer.EndArray();
	Writer << "resourceheadersize" << Index.ResourceHeaderSize;
	TArray<uint8> ChunkBytes;
	{
		FMemoryWriter ChunkAr(ChunkBytes);
		uint32 Tag = UE::ShaderLibrary::Zen::LibraryIndexTag;
		uint32 Count = Index.Libraries.Num();
		ChunkAr << Tag << Count;
		for (const FString& Library : Index.Libraries)
		{
			FTCHARToUTF8 Utf8(*Library);
			uint32 Length = Utf8.Length();
			ChunkAr << Length;
			ChunkAr.Serialize(const_cast<ANSICHAR*>(Utf8.Get()), Length);
		}
	}
	const FCompressedBuffer Chunk = FCompressedBuffer::Compress(FSharedBuffer::Clone(ChunkBytes.GetData(), ChunkBytes.Num()));
	Writer.BeginArray("bulkdata");
	Writer.BeginObject();
	Writer << "id" << ShaderCodeArchive::GetShaderCodeArchiveChunkId(Index.BaseLibraryName, FormatName);
	Writer << "rawsize" << uint64(ChunkBytes.Num());
	Writer.AddBinaryAttachment("data", Chunk.GetRawHash());
	Writer << "filename" << FString::Printf(TEXT("%s/ShaderLibraryIndex-%s.ushaderindex"), *ChunkDirectory, *FormatName.ToString());
	Writer.EndObject();
	Writer.EndArray();
	Writer.BeginObject("build");
	Writer << "recipe" << ZenShaderLibraryInputRecipe;
	Writer << "inputs" << Index.InputHash;
	Writer.EndObject();
	Writer.EndObject();
	FCbPackage Op;
	Op.SetObject(Writer.Save().AsObject());
	Op.AddAttachment(FCbAttachment(Chunk));
	return Op;
}

/** Loads what BuildShaderLibraryIndexOp wrote. False for an op of another type or version. */
static bool LoadShaderLibraryIndexOp(FCbObjectView Op, FShaderLibraryIndex& OutIndex)
{
	OutIndex = {};
	if (!Op["type"].AsString().Equals(ShaderLibraryIndexOpType) || Op["version"].AsUInt32() != ShaderLibraryPublicationVersion
		|| Op["stages"].AsArrayView().Num() != Op["stagechunks"].AsArrayView().Num())
	{
		return false;
	}
	OutIndex.BaseLibraryName = FString(Op["base"].AsString());
	for (FCbFieldView Library : Op["libraries"])
	{
		OutIndex.Libraries.Emplace(Library.AsString());
	}
	FCbFieldViewIterator ChunkId = Op["stagechunks"].CreateViewIterator();
	for (FCbFieldView Name : Op["stages"])
	{
		OutIndex.Stages.Add({ FString(Name.AsString()), ChunkId.AsInt32(INDEX_NONE) });
		++ChunkId;
	}
	OutIndex.ResourceHeaderSize = Op["resourceheadersize"].AsUInt32();
	if (Op["build"]["recipe"].AsUInt32() == ZenShaderLibraryInputRecipe)
	{
		OutIndex.InputHash = Op["build"]["inputs"].AsHash();
	}
	return true;
}

/** The selected oplog of a cook's target: read through a client of its own, appended to through the target's package writer. */
class FCookShaderLibraryOplog final : public IShaderLibraryOplog
{
public:
	/** Null with OutError set when the target's package writer has no store or the store cannot be reached. */
	static TUniquePtr<FCookShaderLibraryOplog> TryOpen(FCookDirector& Cooker, const ITargetPlatform* TargetPlatform, FString& OutError)
	{
		ICookedPackageWriter::FCookStoreInfo Host;
		if (!FCookInternalsAccess::FindOrCreatePackageWriter(Cooker, TargetPlatform).GetCookStoreInfo(Host))
		{
			OutError = TEXT("Selected package writer has no external cook store");
			return nullptr;
		}
		TUniquePtr<FCookShaderLibraryOplog> Oplog(new FCookShaderLibraryOplog(Cooker, TargetPlatform, Host));
		if (!Oplog->Client.TryInitializeReadOnly(Host.ProjectId, Host.OplogId).IsOk())
		{
			OutError = TEXT("Cannot connect to selected shader ProjectStore");
			return nullptr;
		}
		return Oplog;
	}

	virtual bool GetOps(TConstArrayView<FString> Keys, FStringView Fields, TArray<FCbObject>& OutOps) override
	{
		return TryGetPublishedShaderLibraryOps(Client.GetOplogEntries({}, {}, TArray<FString>(Keys), Fields).Get(), Keys, OutOps);
	}

	virtual void ReadAttachments(TConstArrayView<FIoHash> RawHashes,
		TFunctionRef<void(const FIoHash& RawHash, TIoStatusOr<FIoBuffer> Result)> Callback) override
	{
		constexpr int32 BatchSize = 128;
		for (int32 StartIndex = 0; StartIndex < RawHashes.Num(); StartIndex += BatchSize)
		{
			Client.ReadChunks(RawHashes.Mid(StartIndex, BatchSize),
				[&Callback](const FIoHash& RawHash, TIoStatusOr<FIoBuffer> Result) { Callback(RawHash, MoveTemp(Result)); });
		}
	}

	virtual FIoStatus AppendOp(FCbPackage&& Op) override
	{
		return FCookInternalsAccess::FindOrCreatePackageWriter(Cooker, TargetPlatform).AppendCookArtifact(MoveTemp(Op)).Status();
	}

private:
	FCookShaderLibraryOplog(FCookDirector& InCooker, const ITargetPlatform* InTargetPlatform, const ICookedPackageWriter::FCookStoreInfo& Host)
		: Cooker(InCooker)
		, TargetPlatform(InTargetPlatform)
		, Client(Host.HostName, Host.HostPort)
	{
	}

	/** Owns the cook state that owns this. */
	FCookDirector& Cooker;
	const ITargetPlatform* TargetPlatform;
	UE::FZenStoreHttpClient Client;
};

/** The oplog of TargetPlatform, whose state State is, opened on first use. Null with OutError set when it cannot be opened. */
static IShaderLibraryOplog* FindOrOpenShaderLibraryOplog(FZenShaderCookState::FTarget& State, FCookDirector& Cooker,
	const ITargetPlatform* TargetPlatform, FString& OutError)
{
	if (!State.Oplog)
	{
		State.Oplog = FCookShaderLibraryOplog::TryOpen(Cooker, TargetPlatform, OutError);
		State.DlcName = FCookInternalsAccess::GetCookByTheBookOptions(Cooker).DlcName;
	}
	return State.Oplog.Get();
}

/** The ops with Keys, in their order: an empty object for a key that the oplog has no op for. */
static bool ReadPublishedShaderLibraryOps(IShaderLibraryOplog& Oplog, TConstArrayView<FString> Keys, FStringView Fields, TArray<FCbObject>& OutOps)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(ZenShaders::ReadLibraryOps);
	TRACE_COUNTER_ADD(ZenShaderLibraryOpQueries, Keys.Num());
	if (!Oplog.GetOps(Keys, Fields, OutOps))
	{
		TRACE_COUNTER_INCREMENT(ZenShaderLibraryOpReadFailures);
		return false;
	}
	return true;
}

/**
 * Passes the raw bytes of each attachment of RawHashes, which are distinct, to Consume. Consume fails by setting its
 * error. OutFailures holds why, for each of RawHashes that failed: it was not answered, could not be read, does not
 * have its hash, or Consume failed; Describe names the attachment in the reason. The attachments after a failure are
 * still passed to Consume. OutError is the first failure, or that the oplog answered for a hash that is not in
 * RawHashes, which neither Describe nor Consume is given.
 */
static bool ReadShaderLibraryAttachments(IShaderLibraryOplog& Oplog, TConstArrayView<FIoHash> RawHashes,
	TFunctionRef<FString(const FIoHash& RawHash)> Describe,
	TFunctionRef<void(const FIoHash& RawHash, FMemoryView Bytes, FString& OutConsumeError)> Consume,
	TMap<FIoHash, FString>& OutFailures, FString& OutError)
{
	OutFailures.Reset();
	OutError.Reset();
	TSet<FIoHash> Unanswered(RawHashes);
	Oplog.ReadAttachments(RawHashes, [&](const FIoHash& RawHash, TIoStatusOr<FIoBuffer> Result)
		{
			if (Unanswered.Remove(RawHash) == 0)
			{
				if (OutError.IsEmpty())
				{
					OutError = FString::Printf(TEXT("The selected shader ProjectStore answered with attachment %s, which was not asked for"), *LexToString(RawHash));
				}
				return;
			}
			FString Failure;
			if (!Result.IsOk())
			{
				Failure = FString::Printf(TEXT("Cannot read %s"), *Describe(RawHash));
			}
			else
			{
				const FIoBuffer Bytes = Result.ConsumeValueOrDie();
				if (FIoHash::HashBuffer(Bytes.GetView()) != RawHash)
				{
					Failure = FString::Printf(TEXT("Hash mismatch for %s"), *Describe(RawHash));
				}
				else
				{
					Consume(RawHash, Bytes.GetView(), Failure);
				}
			}
			if (!Failure.IsEmpty())
			{
				OutFailures.Add(RawHash, MoveTemp(Failure));
			}
		});
	for (const FIoHash& RawHash : RawHashes)
	{
		if (Unanswered.Contains(RawHash))
		{
			OutFailures.Add(RawHash, FString::Printf(TEXT("The selected shader ProjectStore did not answer the read of %s"), *Describe(RawHash)));
		}
	}
	if (OutError.IsEmpty() && !OutFailures.IsEmpty())
	{
		for (const FIoHash& RawHash : RawHashes)
		{
			if (const FString* Failure = OutFailures.Find(RawHash))
			{
				OutError = *Failure;
				break;
			}
		}
	}
	return OutError.IsEmpty();
}

/**
 * Checks the metadata of published library ops as staging does (PrepareZenShaderLibraryInputs): that the store has
 * it, that it has its hash, that it loads, that its Stage views are named, and that it is of the library and format
 * of its op. The cook takes nothing from the metadata; an op that fails is one that staging refuses. Keys and MetadataHashes are parallel,
 * and a zero hash is not checked. OutFailures holds why, by index, for each op that fails. Fails only when the
 * oplog answers for an attachment that was not asked for.
 */
static const TCHAR* const PublishedShaderLibraryOpWithoutMetadata = TEXT("Published ShaderLibrary op has no metadata");

static bool CheckPublishedShaderLibraryMetadata(IShaderLibraryOplog& Oplog, TConstArrayView<FString> Keys,
	TConstArrayView<FIoHash> MetadataHashes, TMap<int32, FString>& OutFailures, FString& OutError)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(ZenShaders::ReadAndParsePublishedLibraryMetadata);
	OutFailures.Reset();
	OutError.Reset();
	// Metadata names its library and format, so ops share it only in a damaged oplog; each op is judged on its own.
	TArray<FIoHash> Distinct;
	TSet<FIoHash> Seen;
	for (const FIoHash& MetadataHash : MetadataHashes)
	{
		bool bSeen = MetadataHash.IsZero();
		if (!bSeen)
		{
			Seen.Add(MetadataHash, &bSeen);
		}
		if (!bSeen)
		{
			Distinct.Add(MetadataHash);
		}
	}
	struct FChecked
	{
		FString NamedOpKey;
		FString Failure;
		/** Whether Failure is followed by the key of the op it is reported for. */
		bool bFailureNamesOp = false;
	};
	TMap<FIoHash, FChecked> Checked;
	Checked.Reserve(Distinct.Num());
	// A batch bounds the metadata held in memory. It is hashed and loaded in parallel, which the serial Consume of
	// ReadShaderLibraryAttachments cannot do; an attachment that was not asked for is handled as it is there.
	constexpr int32 BatchSize = 128;
	for (int32 Start = 0; Start < Distinct.Num(); Start += BatchSize)
	{
		const TConstArrayView<FIoHash> Batch = MakeArrayView(Distinct).Mid(Start, BatchSize);
		TMap<FIoHash, FIoBuffer> Read;
		Oplog.ReadAttachments(Batch, [&](const FIoHash& RawHash, TIoStatusOr<FIoBuffer> Result)
			{
				if (!Batch.Contains(RawHash))
				{
					if (OutError.IsEmpty())
					{
						OutError = FString::Printf(TEXT("The selected shader ProjectStore answered with attachment %s, which was not asked for"), *LexToString(RawHash));
					}
				}
				else if (Result.IsOk())
				{
					Read.Add(RawHash, Result.ConsumeValueOrDie());
				}
			});
		if (!OutError.IsEmpty())
		{
			return false;
		}
		TArray<FChecked> Results;
		Results.SetNum(Batch.Num());
		ParallelFor(Batch.Num(), [&Results, &Read, Batch](int32 Index)
			{
				FChecked& Result = Results[Index];
				const FIoBuffer* Bytes = Read.Find(Batch[Index]);
				FZenShaderLibraryOutput Metadata;
				if (!Bytes)
				{
					Result.Failure = TEXT("Cannot read published ShaderLibrary metadata");
					Result.bFailureNamesOp = true;
				}
				else if (FIoHash::HashBuffer(Bytes->GetView()) != Batch[Index])
				{
					Result.Failure = TEXT("Hash mismatch for published ShaderLibrary metadata");
					Result.bFailureNamesOp = true;
				}
				else if (LoadZenShaderLibraryMetadata(Bytes->GetView(), Metadata, Result.Failure))
				{
					if (Algo::AnyOf(Metadata.StageViews, [](const FShaderLibraryStageMetadata& Stage) { return Stage.Name.IsEmpty(); }))
					{
						Result.Failure = TEXT("Published ShaderLibrary metadata has an unnamed Stage view");
					}
					else
					{
						Result.NamedOpKey = MakeZenShaderLibraryOpKey(Metadata.LibraryName, Metadata.FormatName);
					}
				}
			});
		for (int32 Index = 0; Index < Batch.Num(); ++Index)
		{
			Checked.Add(Batch[Index], MoveTemp(Results[Index]));
		}
	}
	for (int32 Index = 0; Index < MetadataHashes.Num(); ++Index)
	{
		if (MetadataHashes[Index].IsZero())
		{
			continue;
		}
		const FChecked& Result = Checked.FindChecked(MetadataHashes[Index]);
		if (!Result.Failure.IsEmpty())
		{
			OutFailures.Add(Index, Result.bFailureNamesOp ? FString::Printf(TEXT("%s %s"), *Result.Failure, *Keys[Index]) : Result.Failure);
		}
		else if (!Keys[Index].Equals(Result.NamedOpKey, ESearchCase::IgnoreCase))
		{
			OutFailures.Add(Index, TEXT("Published ShaderLibrary metadata identity mismatch"));
		}
	}
	return true;
}

/** A published index or library op that is unreadable: it is incompatible, or its attachment is missing, damaged or unparsable. */
struct FUnreadableShaderLibraryInput
{
	FString Key;
	FString Reason;
};

/**
 * Reads which packages the package libraries that the index ops of Formats list hold, and with which description.
 * What an earlier read found for Formats is dropped first; what this read finds is installed only if the read
 * succeeds.
 * A library that the oplog holds but that is unreadable is not installed, a library whose op names no metadata or
 * whose metadata fails CheckPublishedShaderLibraryMetadata is installed with its packages and without its op, and
 * its key is added to State.KeysPendingMetadataRepair, an unreadable index is
 * installed with its library names only, and all are named in OutUnreadable; the read still succeeds. OutUnreadable
 * of a failed read means nothing. A store that fails to hand out an attachment is not told from one that does not have it.
 */
static bool ReadPublishedPackageLibraries(FZenShaderCookState::FTarget& State, IShaderLibraryOplog& Oplog, const FString& BaseLibraryName,
	TConstArrayView<FName> Formats, TArray<FUnreadableShaderLibraryInput>& OutUnreadable, FString& OutError)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(ZenShaders::ReadPackageLibraries);
	OutUnreadable.Reset();
	OutError.Reset();
	for (FName Format : Formats)
	{
		if (const FShaderLibraryIndex* Known = State.PublishedIndexes.Find(Format))
		{
			for (const FString& Library : Known->Libraries)
			{
				const FString Key = MakeZenShaderLibraryOpKey(Library, Format);
				State.PublishedOps.Remove(Key);
				State.KeysPendingMetadataRepair.Remove(Key);
			}
		}
		State.PublishedIndexes.Remove(Format);
		State.PublishedPackages.Remove(Format);
	}
	TArray<FString> IndexKeys;
	IndexKeys.Reserve(Formats.Num());
	for (FName Format : Formats) { IndexKeys.Add(MakeShaderLibraryIndexOpKey(Format, State.DlcName)); }
	TArray<FCbObject> IndexOps;
	if (!ReadPublishedShaderLibraryOps(Oplog, IndexKeys, PublishedShaderLibraryIndexOpFields, IndexOps))
	{
		OutError = FString::Printf(TEXT("Cannot read published shader library indexes of %ls from selected shader ProjectStore"), *BaseLibraryName);
		return false;
	}
	struct FLibrary
	{
		FName Format;
		FString Name;
		FString Key;
		FCbObject Op;
	};
	TArray<FLibrary> Libraries;
	TArray<FString> Keys;
	TMap<FName, FShaderLibraryIndex> Indexes;
	for (int32 FormatIndex = 0; FormatIndex < Formats.Num(); ++FormatIndex)
	{
		if (!IndexOps[FormatIndex] || !IsLiveShaderLibraryOp(IndexOps[FormatIndex]))
		{
			continue;
		}
		FShaderLibraryIndex Index;
		if (!LoadShaderLibraryIndexOp(IndexOps[FormatIndex], Index))
		{
			OutUnreadable.Add({ IndexKeys[FormatIndex], TEXT("Incompatible published shader library index") });
			// Installed with the library names it has and nothing else: its libraries are not read, and publication
			// replaces them and it, or retires them when the cook no longer has them.
			FShaderLibraryIndex& Listed = Indexes.Add(Formats[FormatIndex]);
			for (FCbFieldView Library : IndexOps[FormatIndex]["libraries"])
			{
				Listed.Libraries.Emplace(Library.AsString());
			}
			Listed.Libraries.Sort();
			Listed.Libraries.SetNum(Algo::Unique(Listed.Libraries));
			continue;
		}
		// Libraries of another base name are not this cook's input; publication retires them.
		if (Index.BaseLibraryName == BaseLibraryName)
		{
			for (const FString& Library : Index.Libraries)
			{
				Keys.Add(MakeZenShaderLibraryOpKey(Library, Formats[FormatIndex]));
				Libraries.Add({ Formats[FormatIndex], Library, Keys.Last() });
			}
		}
		Indexes.Add(Formats[FormatIndex], MoveTemp(Index));
	}
	TArray<FCbObject> Ops;
	if (!Keys.IsEmpty() && !ReadPublishedShaderLibraryOps(Oplog, Keys, PublishedPackageLibraryOpFields, Ops))
	{
		OutError = FString::Printf(TEXT("Cannot read published package libraries of %ls from selected shader ProjectStore"), *BaseLibraryName);
		return false;
	}
	TArray<FIoHash> MetadataHashes;
	MetadataHashes.SetNum(Libraries.Num());
	for (int32 Index = 0; Index < Libraries.Num(); ++Index)
	{
		// A listed library that is absent was not published before its cook stopped.
		if (!Ops[Index] || !IsLiveShaderLibraryOp(Ops[Index]))
		{
			continue;
		}
		FLibrary& Library = Libraries[Index];
		if (!Ops[Index]["type"].AsString().Equals(UTF8TEXTVIEW("ShaderLibrary")) || Ops[Index]["version"].AsUInt32() != 1
			|| Ops[Index]["records"].AsAttachment().IsZero())
		{
			OutUnreadable.Add({ Library.Key, TEXT("Incompatible published ShaderLibrary op") });
			continue;
		}
		Library.Op = MoveTemp(Ops[Index]);
		MetadataHashes[Index] = Library.Op["metadata"].AsAttachment();
	}
	TMap<int32, FString> MetadataFailures;
	if (!CheckPublishedShaderLibraryMetadata(Oplog, Keys, MetadataHashes, MetadataFailures, OutError))
	{
		return false;
	}
	// A library holds the same packages in every format, so the formats share its records.
	TMultiMap<FIoHash, int32> LibrariesByRecords;
	TArray<FIoHash> RecordsHashes;
	for (int32 Index = 0; Index < Libraries.Num(); ++Index)
	{
		if (!Libraries[Index].Op)
		{
			continue;
		}
		// An op that names no metadata fails as one whose metadata is not in the store.
		if (MetadataHashes[Index].IsZero())
		{
			MetadataFailures.Add(Index, PublishedShaderLibraryOpWithoutMetadata);
		}
		// A library whose metadata fails keeps its packages: the cook publishes it again with the packages that it
		// holds from outside the cook.
		if (const FString* Failure = MetadataFailures.Find(Index))
		{
			OutUnreadable.Add({ Libraries[Index].Key, *Failure });
		}
		const FIoHash RecordsHash = Libraries[Index].Op["records"].AsAttachment();
		if (!LibrariesByRecords.Contains(RecordsHash))
		{
			RecordsHashes.Add(RecordsHash);
		}
		LibrariesByRecords.Add(RecordsHash, Index);
	}
	TMap<FString, FCbObject> LibraryOps;
	TMap<FName, TMap<FName, FPublishedPackage>> Packages;
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(ZenShaders::ReadAndParsePublishedLibraryRecords);
		TMap<FIoHash, FString> RecordsFailures;
		FString RecordsError;
		if (!ReadShaderLibraryAttachments(Oplog, RecordsHashes,
			[&](const FIoHash& RecordsHash)
			{
				return FString::Printf(TEXT("published ShaderLibrary package records of %s"), *Libraries[*LibrariesByRecords.Find(RecordsHash)].Key);
			},
			[&](const FIoHash& RecordsHash, FMemoryView Bytes, FString& OutConsumeError)
			{
				TMap<FName, FIoHash> Records;
				if (!LoadZenShaderLibraryRecords(Bytes, Records, OutConsumeError))
				{
					return;
				}
				for (auto It = LibrariesByRecords.CreateConstKeyIterator(RecordsHash); It; ++It)
				{
					FLibrary& Library = Libraries[It.Value()];
					TMap<FName, FPublishedPackage>& FormatPackages = Packages.FindOrAdd(Library.Format);
					for (const TPair<FName, FIoHash>& Record : Records)
					{
						FormatPackages.Add(Record.Key, { Record.Value, Library.Name });
					}
					if (!MetadataFailures.Contains(It.Value()))
					{
						LibraryOps.Add(Library.Key, MoveTemp(Library.Op));
					}
				}
			}, RecordsFailures, RecordsError))
		{
			if (RecordsFailures.IsEmpty())
			{
				OutError = MoveTemp(RecordsError);
				return false;
			}
			for (const TPair<FIoHash, FString>& Failure : RecordsFailures)
			{
				for (auto It = LibrariesByRecords.CreateConstKeyIterator(Failure.Key); It; ++It)
				{
					if (!MetadataFailures.Contains(It.Value()))
					{
						OutUnreadable.Add({ Libraries[It.Value()].Key, Failure.Value });
					}
				}
			}
		}
	}
	State.PublishedIndexes.Append(MoveTemp(Indexes));
	State.PublishedOps.Append(MoveTemp(LibraryOps));
	State.PublishedPackages.Append(MoveTemp(Packages));
	for (const TPair<int32, FString>& Failure : MetadataFailures)
	{
		State.KeysPendingMetadataRepair.Add(Libraries[Failure.Key].Key);
	}
	return true;
}

/** The names the shader libraries know the targeted shader formats by: format and shader platform. */
static TArray<FName> GetShaderFormatAndPlatformNames(const ITargetPlatform* TargetPlatform)
{
	TArray<FName> Formats;
	TargetPlatform->GetAllTargetedShaderFormats(Formats);
	for (FName& Format : Formats)
	{
		const EShaderPlatform Platform = ShaderFormatToLegacyShaderPlatform(Format);
		Format = FName(FDataDrivenShaderPlatformInfo::GetShaderFormat(Platform).ToString() + TEXT("-") + FDataDrivenShaderPlatformInfo::GetName(Platform).ToString());
	}
	return Formats;
}

/**
 * Reads the ops that the Global library published into State.PublishedOps: one for each of Formats that has a live
 * op. A live op that is incompatible, that names no metadata, or whose metadata fails
 * CheckPublishedShaderLibraryMetadata, is named in OutUnreadable and left out, so the cook publishes the library
 * again; the key of one whose metadata is absent or fails is added to State.KeysPendingMetadataRepair. What an
 * earlier read installed for Formats is dropped first, also when the read fails.
 */
static bool ReadPublishedGlobalLibraryOps(FZenShaderCookState::FTarget& State, IShaderLibraryOplog& Oplog, TConstArrayView<FName> Formats,
	TArray<FUnreadableShaderLibraryInput>& OutUnreadable, FString& OutError)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(ZenShaders::ReadPublishedGlobalLibraryOps);
	OutUnreadable.Reset();
	OutError.Reset();
	TArray<FString> Keys;
	Keys.Reserve(Formats.Num());
	for (FName Format : Formats)
	{
		Keys.Add(MakeZenShaderLibraryOpKey(TEXT("Global"), Format));
		State.PublishedOps.Remove(Keys.Last());
		State.KeysPendingMetadataRepair.Remove(Keys.Last());
	}
	TArray<FCbObject> Ops;
	if (!ReadPublishedShaderLibraryOps(Oplog, Keys, PublishedShaderLibraryOpFields, Ops))
	{
		OutError = TEXT("Cannot read published ShaderLibrary ops of Global from selected shader ProjectStore");
		return false;
	}
	TArray<FIoHash> MetadataHashes;
	MetadataHashes.SetNum(Formats.Num());
	TArray<int32> WithoutMetadata;
	for (int32 Index = 0; Index < Formats.Num(); ++Index)
	{
		// Without an op the library is new; a key-only op is its retirement.
		if (!Ops[Index] || !IsLiveShaderLibraryOp(Ops[Index]))
		{
			continue;
		}
		if (!Ops[Index]["type"].AsString().Equals(UTF8TEXTVIEW("ShaderLibrary")) || Ops[Index]["version"].AsUInt32() != 1)
		{
			OutUnreadable.Add({ Keys[Index], TEXT("Incompatible published ShaderLibrary op") });
			continue;
		}
		MetadataHashes[Index] = Ops[Index]["metadata"].AsAttachment();
		if (MetadataHashes[Index].IsZero())
		{
			WithoutMetadata.Add(Index);
		}
	}
	TMap<int32, FString> MetadataFailures;
	if (!CheckPublishedShaderLibraryMetadata(Oplog, Keys, MetadataHashes, MetadataFailures, OutError))
	{
		return false;
	}
	for (int32 Index : WithoutMetadata)
	{
		MetadataFailures.Add(Index, PublishedShaderLibraryOpWithoutMetadata);
	}
	for (int32 Index = 0; Index < Formats.Num(); ++Index)
	{
		if (const FString* Failure = MetadataFailures.Find(Index))
		{
			OutUnreadable.Add({ Keys[Index], *Failure });
			State.KeysPendingMetadataRepair.Add(Keys[Index]);
		}
		else if (!MetadataHashes[Index].IsZero())
		{
			State.PublishedOps.Add(Keys[Index], MoveTemp(Ops[Index]));
		}
	}
	return true;
}

static FZenShaderLibraryOutput MovePreparedToZen(FShaderLibraryPreparedOutput&& Prepared)
{
	FZenShaderLibraryOutput Result;
	Result.LibraryName = MoveTemp(Prepared.LibraryName);
	Result.FormatName = Prepared.FormatName;
	Result.ResourceHeaderSize = Prepared.ResourceHeaderSize;
	Result.Reusable = MoveTemp(Prepared.Reusable);
	Result.RequiredRuntimeMaps = MoveTemp(Prepared.CurrentGlobalMaps);
	Result.ReadyResources = MoveTemp(Prepared.ReadyResources);
	Result.StageViews = MoveTemp(Prepared.StageViews);
	return Result;
}

/**
 * The description each package op committed: the hash under the description key, or the no-description identity
 * for an op without one. The writer's entries hold every package op of the selected oplog: loaded from it at
 * startup and replaced by each commit, those of cook workers included.
 */
static TArray<FCommittedPackageRecord> CollectCommittedPackageRecords(
	TConstArrayView<IPackageStoreWriter::FOplogCookInfo> CookInfos)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(ZenShaders::CollectCommittedRecords);
	using FAttachment = IPackageStoreWriter::FOplogCookInfo::FAttachment;
	// Attachment keys are interned, so one that was never interned is on no op.
	const UTF8CHAR* DescriptionId = UE::FZenStoreHttpClient::FindAttachmentId(ShaderLibraryDescriptionAttachmentKey);
	TArray<FCommittedPackageRecord> Records;
	Records.Reserve(CookInfos.Num());
	for (const IPackageStoreWriter::FOplogCookInfo& CookInfo : CookInfos)
	{
		const FAttachment* Description = Algo::FindBy(CookInfo.Attachments, DescriptionId, &FAttachment::Key);
		Records.Add({ CookInfo.PackageName, Description ? Description->Hash : GetNoShaderLibraryDescriptionHash() });
	}
	return Records;
}

static bool IsShaderLibraryMemberInStage(const FShaderLibraryMember& Member, const FShaderLibraryStageMetadata& Stage)
{
	return Stage.ChunkId == INDEX_NONE ? Member.Type == EPackageReferenceType::Stage : Stage.Packages.Contains(Member.PackageName);
}

/**
 * The members of the base library's package libraries, by library and sorted by name: every package of the cook that
 * committed a shader description, and every package outside the cook whose description its library already holds.
 */
static bool SelectShaderLibraryMembers(const FZenShaderCookState::FTarget& State, TConstArrayView<FCommittedPackageRecord> Records,
	const FString& BaseLibraryName, FName FormatName, bool bSplitByPlugin,
	TMap<FString, TArray<FShaderLibraryMember>>& OutMembersByLibrary, FString& OutError)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(ZenShaders::SelectCommittedDescriptions);
	OutMembersByLibrary.Reset();
	const TMap<FName, FPublishedPackage>* PublishedPackages = State.PublishedPackages.Find(FormatName);
	const FIoHash& NoDescriptionHash = GetNoShaderLibraryDescriptionHash();
	TSet<FName> Committed;
	TMap<FIoHash, FName> PackagesByHash;
	for (const FCommittedPackageRecord& Record : Records)
	{
		const FName PackageName = Record.PackageName;
		const FZenShaderCookState::FTarget::FPackageReference* Reference = State.PackageReferences.Find(PackageName);
		if (!Reference || State.FailedCurrentPackages.Contains(PackageName))
		{
			continue;
		}
		const FIoHash& Hash = Record.DescriptionHash;
		const bool bReferenced = Reference->Type != EPackageReferenceType::Unreferenced;
		if (bReferenced)
		{
			const FIoHash* Expected = State.AcceptedPackageDescriptions.Find(PackageName);
			if (Expected && *Expected != Hash)
			{
				OutError = FString::Printf(TEXT("Committed shader description for %ls differs from accepted save"), *PackageName.ToString());
				return false;
			}
			if (Hash.IsZero())
			{
				if (Reference->bCurrent)
				{
					OutError = FString::Printf(TEXT("Current package %ls has an invalid committed shader description"), *PackageName.ToString());
					return false;
				}
				continue;
			}
			Committed.Add(PackageName);
			if (Hash == NoDescriptionHash)
			{
				continue; // The package committed no shader maps.
			}
		}
		const FString Library = MakePackageShaderLibraryName(BaseLibraryName, PackageName, bSplitByPlugin);
		if (!bReferenced)
		{
			// A package outside the cook stays in the library that holds its description. In any other library its
			// stored shaders would have no op that keeps them.
			const FPublishedPackage* Published = PublishedPackages ? PublishedPackages->Find(PackageName) : nullptr;
			if (Reference->bCurrent || Hash.IsZero() || Hash == NoDescriptionHash || !Published || !Published->Holds(Hash, Library))
			{
				continue;
			}
		}
		const FName* Other = PackagesByHash.Find(Hash);
		if (Other && *Other != PackageName)
		{
			OutError = TEXT("Distinct packages share one package-specific shader description");
			return false;
		}
		PackagesByHash.Add(Hash, PackageName);
		// A member's name is hashed and published: lowercase, as the op key is, whatever spelling the name table holds.
		OutMembersByLibrary.FindOrAdd(Library).Add({ FName(PackageName.ToString().ToLower()), Hash, Reference->Type });
	}
	for (const TPair<FName, FZenShaderCookState::FTarget::FPackageReference>& Pair : State.PackageReferences)
	{
		if (Pair.Value.Type == EPackageReferenceType::Unreferenced || State.FailedCurrentPackages.Contains(Pair.Key))
		{
			continue;
		}
		if (Pair.Value.bCurrent && (!State.AcceptedPackageDescriptions.Contains(Pair.Key) || !Committed.Contains(Pair.Key)))
		{
			OutError = FString::Printf(TEXT("Current package %ls has no matching accepted shader record"), *Pair.Key.ToString());
			return false;
		}
	}
	if (PublishedPackages)
	{
		for (const TPair<FName, FPublishedPackage>& Pair : *PublishedPackages)
		{
			const FZenShaderCookState::FTarget::FPackageReference* Reference = State.PackageReferences.Find(Pair.Key);
			if (Reference && Reference->Type != EPackageReferenceType::Unreferenced
				&& (State.FailedCurrentPackages.Contains(Pair.Key) || !Committed.Contains(Pair.Key)))
			{
				OutError = FString::Printf(TEXT("Required committed shader input %ls is missing or failed"), *Pair.Key.ToString());
				return false;
			}
		}
	}
	for (TPair<FString, TArray<FShaderLibraryMember>>& Pair : OutMembersByLibrary)
	{
		Pair.Value.Sort([](const FShaderLibraryMember& A, const FShaderLibraryMember& B) { return A.PackageName.LexicalLess(B.PackageName); });
	}
	return true;
}

/**
 * Makes the descriptions of Members available in State.CommittedDescriptions: from the reuse decisions of this cook
 * where one holds the committed hash, else from Oplog.
 */
static bool LoadMemberShaderDescriptions(FZenShaderCookState::FTarget& State, IShaderLibraryOplog& Oplog,
	TConstArrayView<FShaderLibraryMember> Members, FString& OutError)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(ZenShaders::FetchAndParseDescriptions);
	OutError.Reset();
	TMap<FIoHash, FName> PackagesByHash;
	[[maybe_unused]] int64 DescriptionsReused = 0;
	for (const FShaderLibraryMember& Member : Members)
	{
		if (State.CommittedDescriptions.Contains(Member.PackageName))
		{
			continue; // A package commits one description, and a member of several formats is listed once for each.
		}
		FZenShaderCookState::FTarget::FAvailableDescription* Available = State.AvailableDescriptions.Find(Member.PackageName);
		if (Available && Available->Hash == Member.DescriptionHash && Available->Capture.PackageName == Member.PackageName)
		{
			State.CommittedDescriptions.Add(Member.PackageName, MoveTemp(Available->Capture));
			State.AvailableDescriptions.Remove(Member.PackageName);
			++DescriptionsReused;
			continue;
		}
		PackagesByHash.Add(Member.DescriptionHash, Member.PackageName);
	}
	TRACE_COUNTER_ADD(ZenShaderDescriptionsReused, DescriptionsReused);
	TRACE_COUNTER_ADD(ZenShaderDescriptionsQueuedForFetch, PackagesByHash.Num());
	TArray<FIoHash> Hashes;
	PackagesByHash.GetKeys(Hashes);
	TMap<FIoHash, FString> Failures;
	return ReadShaderLibraryAttachments(Oplog, Hashes,
		[&PackagesByHash](const FIoHash& Hash)
		{
			return FString::Printf(TEXT("committed shader description for %s"), *PackagesByHash.FindChecked(Hash).ToString());
		},
		[&](const FIoHash& Hash, FMemoryView Bytes, FString& OutConsumeError)
		{
			const FName PackageName = PackagesByHash.FindChecked(Hash);
			FShaderLibraryCaptureOutput Description;
			if (!ParseShaderLibraryDescription(FCbObjectView(Bytes.GetData()), Description) || Description.PackageName != PackageName)
			{
				OutConsumeError = FString::Printf(TEXT("Invalid committed shader description for %ls"), *PackageName.ToString());
				return;
			}
			State.CommittedDescriptions.Add(PackageName, MoveTemp(Description));
		}, Failures, OutError);
}

/** Hashes the inputs of a publication. Every value has a fixed width or is preceded by its length. */
class FShaderLibraryInputHasher
{
public:
	void AddScalar(uint64 Value)
	{
		uint8 Bytes[8];
		for (uint32 Index = 0; Index != 8; ++Index) { Bytes[Index] = uint8(Value >> (Index * 8)); }
		Builder.Update(Bytes, sizeof(Bytes));
	}

	void AddString(const FString& Value)
	{
		FTCHARToUTF8 Utf8(*Value);
		AddScalar(Utf8.Length());
		Builder.Update(Utf8.Get(), Utf8.Length());
	}

	void AddHash(const FIoHash& Value)
	{
		Builder.Update(Value.GetBytes(), sizeof(FIoHash));
	}

	FIoHash Finalize()
	{
		return Builder.Finalize();
	}

private:
	FIoHashBuilder Builder;
};

/**
 * What decides one package library's op: its members with their description hashes and how they are referenced, the
 * Stages they are in, and the directory its chunks are named in. Members is sorted; Stages and Destinations are parallel.
 */
static FIoHash HashPackageLibraryInputs(const FString& LibraryName, FName FormatName, uint32 ResourceHeaderSize,
	TConstArrayView<FShaderLibraryMember> Members, TConstArrayView<FShaderLibraryStageMetadata> Stages, TConstArrayView<FString> Destinations,
	const FString& ChunkDirectory)
{
	FShaderLibraryInputHasher Hasher;
	Hasher.AddString(TEXT("ZenPackageShaderLibraryInputs"));
	Hasher.AddScalar(ZenShaderLibraryInputRecipe);
	Hasher.AddString(LibraryName);
	Hasher.AddString(FormatName.ToString());
	Hasher.AddString(ChunkDirectory);
	Hasher.AddScalar(ResourceHeaderSize);
	Hasher.AddScalar(Members.Num());
	for (const FShaderLibraryMember& Member : Members)
	{
		Hasher.AddString(Member.PackageName.ToString());
		Hasher.AddHash(Member.DescriptionHash);
		Hasher.AddScalar(static_cast<uint64>(Member.Type));
	}
	for (int32 StageIndex = 0; StageIndex < Stages.Num(); ++StageIndex)
	{
		bool bAnyMember = false;
		for (int32 MemberIndex = 0; MemberIndex < Members.Num(); ++MemberIndex)
		{
			if (IsShaderLibraryMemberInStage(Members[MemberIndex], Stages[StageIndex]))
			{
				if (!bAnyMember)
				{
					Hasher.AddString(Stages[StageIndex].Name);
					Hasher.AddString(Destinations[StageIndex]);
					Hasher.AddScalar(static_cast<uint64>(static_cast<int64>(Stages[StageIndex].ChunkId)));
					bAnyMember = true;
				}
				Hasher.AddScalar(MemberIndex);
			}
		}
	}
	return Hasher.Finalize();
}

/** What decides the op of a library without packages, which Global is. MetadataHash identifies its metadata. */
static FIoHash HashShaderPublicationInputs(const FIoHash& MetadataHash,
	TArray<FShaderHash>& RuntimeMaps, TConstArrayView<FString> Destinations, const FString& ChunkDirectory)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(ZenShaders::HashPublicationInputs);
	FShaderLibraryInputHasher Hasher;
	Hasher.AddString(TEXT("ZenShaderLibraryPublicationInputs"));
	Hasher.AddScalar(ZenShaderLibraryInputRecipe);
	Hasher.AddHash(MetadataHash);
	Hasher.AddString(ChunkDirectory);
	RuntimeMaps.Sort();
	RuntimeMaps.SetNum(Algo::Unique(RuntimeMaps));
	Hasher.AddScalar(RuntimeMaps.Num());
	for (FShaderHash Map : RuntimeMaps) { Hasher.AddScalar(Map.Hash); }
	Hasher.AddScalar(Destinations.Num());
	for (const FString& Destination : Destinations) { Hasher.AddString(Destination); }
	return Hasher.Finalize();
}

static bool IsShaderLibraryOpBuiltFrom(const FCbObject* PublishedOp, const FIoHash& Inputs)
{
	return PublishedOp && (*PublishedOp)["build"]["recipe"].AsUInt32() == ZenShaderLibraryInputRecipe
		&& (*PublishedOp)["build"]["inputs"].AsHash() == Inputs;
}

/**
 * Appends Op and installs it in State.PublishedOps. For a key in State.KeysPendingMetadataRepair the metadata that
 * the op names is then checked in the store; when it fails, the op stays appended, is not installed, and the call fails.
 */
static bool AppendShaderLibraryOp(FZenShaderCookState::FTarget& State, IShaderLibraryOplog& Oplog, const FString& Key, FCbPackage&& Op, FString& OutError)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(ZenShaders::AppendLibraryOp);
	TRACE_COUNTER_INCREMENT(ZenShaderAppendAttempts);
	FCbObject Body = Op.GetObject();
	const FIoStatus Status = Oplog.AppendOp(MoveTemp(Op));
	if (!Status.IsOk())
	{
		TRACE_COUNTER_INCREMENT(ZenShaderAppendFailed);
		OutError = FString::Printf(TEXT("Cannot append shader library %s: %s"), *Key, *Status.ToString());
		return false;
	}
	TRACE_COUNTER_INCREMENT(ZenShaderAppendSucceeded);
	if (State.KeysPendingMetadataRepair.Contains(Key))
	{
		// The store keeps an attachment that it already holds, so a damaged one is still there after the append.
		const FIoHash MetadataHash = Body["metadata"].AsAttachment();
		TMap<int32, FString> Failures;
		if (!CheckPublishedShaderLibraryMetadata(Oplog, MakeArrayView(&Key, 1), MakeArrayView(&MetadataHash, 1), Failures, OutError))
		{
			return false;
		}
		if (const FString* Failure = Failures.Find(0))
		{
			OutError = FString::Printf(TEXT("Cannot repair shader library %s: its metadata in the selected shader ProjectStore still fails after publication: %s"), *Key, **Failure);
			return false;
		}
		State.KeysPendingMetadataRepair.Remove(Key);
	}
	State.PublishedOps.Add(Key, MoveTemp(Body));
	return true;
}

static bool RetireShaderLibraryOp(FZenShaderCookState::FTarget& State, IShaderLibraryOplog& Oplog, const FString& Key, FString& OutError)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(ZenShaders::RetireLibrary);
	TRACE_COUNTER_INCREMENT(ZenShaderRetireAttempts);
	const FIoStatus Status = Oplog.AppendOp(MakeShaderLibraryRetirementOp(Key));
	if (!Status.IsOk())
	{
		TRACE_COUNTER_INCREMENT(ZenShaderRetireFailed);
		OutError = FString::Printf(TEXT("Cannot retire shader library %s: %s"), *Key, *Status.ToString());
		return false;
	}
	TRACE_COUNTER_INCREMENT(ZenShaderRetireSucceeded);
	State.PublishedOps.Remove(Key);
	State.KeysPendingMetadataRepair.Remove(Key);
	return true;
}

static bool AppendShaderLibraryIndexOp(FZenShaderCookState::FTarget& State, IShaderLibraryOplog& Oplog, FName FormatName,
	const FShaderLibraryIndex& Index, const FString& ChunkDirectory, FString& OutError)
{
	const FIoStatus Status = Oplog.AppendOp(BuildShaderLibraryIndexOp(Index, FormatName, State.DlcName, ChunkDirectory));
	if (!Status.IsOk())
	{
		OutError = FString::Printf(TEXT("Cannot append shader library index %s: %s"), *MakeShaderLibraryIndexOpKey(FormatName, State.DlcName), *Status.ToString());
		return false;
	}
	State.PublishedIndexes.Add(FormatName, Index);
	return true;
}

static bool RetireShaderLibraryIndexOp(FZenShaderCookState::FTarget& State, IShaderLibraryOplog& Oplog, FName FormatName, FString& OutError)
{
	const FString Key = MakeShaderLibraryIndexOpKey(FormatName, State.DlcName);
	const FIoStatus Status = Oplog.AppendOp(MakeShaderLibraryRetirementOp(Key));
	if (!Status.IsOk())
	{
		OutError = FString::Printf(TEXT("Cannot retire shader library index %s: %s"), *Key, *Status.ToString());
		return false;
	}
	State.PublishedIndexes.Remove(FormatName);
	return true;
}

/** What publishing the package libraries of one format has to do. */
struct FPackageLibraryPlan
{
	/** The libraries that have members, sorted. */
	TArray<FString> Live;
	TMap<FString, FIoHash> LibraryInputs;
	FIoHash IndexInputs;
	/** The libraries of Live whose published op was not built from their inputs. */
	TArray<FString> Dirty;
	bool bIndexPublished = false;

	/** A listed library whose op is gone is published again though the index was published from these inputs. */
	bool IsPublished() const { return bIndexPublished && Dirty.IsEmpty(); }
	/** Building a library needs the stored shaders that this cook holds. */
	bool NeedsStoredResources() const { return !Dirty.IsEmpty(); }
};

static FPackageLibraryPlan PlanPackageShaderLibraries(const FZenShaderCookState::FTarget& State, const FShaderLibraryPublicationSource& Source,
	TConstArrayView<FString> Destinations, const FString& IndexChunkDirectory, const TMap<FString, FString>& ChunkDirectories,
	const TMap<FString, TArray<FShaderLibraryMember>>& MembersByLibrary)
{
	FPackageLibraryPlan Plan;
	MembersByLibrary.GetKeys(Plan.Live);
	Plan.Live.Sort();
	FShaderLibraryInputHasher IndexInputs;
	IndexInputs.AddString(IndexChunkDirectory);
	for (const FString& Library : Plan.Live)
	{
		const FIoHash Inputs = HashPackageLibraryInputs(Library, Source.FormatName, Source.ResourceHeaderSize,
			MembersByLibrary.FindChecked(Library), Source.StageViews, Destinations, ChunkDirectories.FindChecked(Library));
		Plan.LibraryInputs.Add(Library, Inputs);
		IndexInputs.AddString(Library);
		IndexInputs.AddHash(Inputs);
		if (!IsShaderLibraryOpBuiltFrom(State.PublishedOps.Find(MakeZenShaderLibraryOpKey(Library, Source.FormatName)), Inputs))
		{
			Plan.Dirty.Add(Library);
		}
	}
	// The index lists every Stage by name and chunk, also one that no library has a member in. Where a Stage is staged
	// to is in the libraries that have a member in it.
	IndexInputs.AddScalar(Source.StageViews.Num());
	for (const FShaderLibraryStageMetadata& Stage : Source.StageViews)
	{
		IndexInputs.AddString(Stage.Name);
		IndexInputs.AddScalar(static_cast<uint64>(static_cast<int64>(Stage.ChunkId)));
	}
	Plan.IndexInputs = IndexInputs.Finalize();
	const FShaderLibraryIndex* Published = State.PublishedIndexes.Find(Source.FormatName);
	Plan.bIndexPublished = Published && Published->InputHash == Plan.IndexInputs;
	return Plan;
}

/**
 * What one package library publishes from its members, whose descriptions are in State.CommittedDescriptions.
 * InputHash identifies what it is built from. StoredResources are the stored shaders that this cook holds.
 */
static bool BuildPackageLibraryOutput(const FZenShaderCookState::FTarget& State, const FString& Library, TConstArrayView<FShaderLibraryMember> Members,
	const FIoHash& InputHash, const FShaderLibraryPublicationSource& Source, TConstArrayView<FString> Destinations,
	const FString& ChunkDirectory, const TMap<FIoHash, FCompositeBuffer>& StoredResources, FZenShaderLibraryOutput& Output, FString& OutError)
{
	const FName FormatName = Source.FormatName;
	Output = FZenShaderLibraryOutput();
	Output.InputHash = InputHash;
	Output.LibraryName = Library;
	Output.FormatName = FormatName;
	Output.ChunkDirectory = ChunkDirectory;
	Output.ResourceHeaderSize = Source.ResourceHeaderSize;
	TArray<const FShaderLibraryCaptureOutput*> Descriptions;
	Descriptions.Reserve(Members.Num());
	for (const FShaderLibraryMember& Member : Members)
	{
		const FShaderLibraryCaptureOutput& Description = State.CommittedDescriptions.FindChecked(Member.PackageName);
		Descriptions.Add(&Description);
		Output.ConsumedPackageRecords.Add(Member.PackageName, Member.DescriptionHash);
		for (const FShaderLibraryCapturedMap& Map : Description.Maps)
		{
			if (Map.FormatName != FormatName)
			{
				continue;
			}
			// The runtime reads the shader maps of the packages that are staged.
			if (Member.Type == EPackageReferenceType::Stage)
			{
				Output.RequiredRuntimeMaps.Add(Map.ResourceHash);
			}
			// The op keeps every stored form that a member names: a member that is not saved again still names
			// its form when another member no longer names the form that is selected now.
			for (const FShaderLibraryResourceDescriptor& Shader : Map.Shaders)
			{
				Output.RetainedResources.Add(Shader.RawHash);
			}
		}
	}
	TMap<FShaderHash, FShaderLibraryCombinedShader> CombinedShaders;
	CombineShaderLibraryDescriptions(Descriptions, FormatName, CombinedShaders);
	if (!BuildShaderLibraryPiece(Descriptions, FormatName, CombinedShaders, Output.Reusable, OutError))
	{
		return false;
	}
	// The stored shaders of members that were not saved in this cook are kept by the library's published op.
	for (const FIoHash& RawHash : Output.RetainedResources)
	{
		if (const FCompositeBuffer* Ready = StoredResources.Find(RawHash))
		{
			Output.ReadyResources.Add(RawHash, *Ready);
		}
	}
	// A library's piece of a Stage holds the shader maps of its members that the Stage is made for.
	TArray<const FShaderLibraryCaptureOutput*> StageDescriptions;
	for (int32 StageIndex = 0; StageIndex < Source.StageViews.Num(); ++StageIndex)
	{
		const FShaderLibraryStageMetadata& Stage = Source.StageViews[StageIndex];
		StageDescriptions.Reset();
		for (int32 MemberIndex = 0; MemberIndex < Members.Num(); ++MemberIndex)
		{
			if (IsShaderLibraryMemberInStage(Members[MemberIndex], Stage))
			{
				StageDescriptions.Add(Descriptions[MemberIndex]);
			}
		}
		FShaderLibraryMetadataState Piece;
		if (!BuildShaderLibraryPiece(StageDescriptions, FormatName, CombinedShaders, Piece, OutError))
		{
			return false;
		}
		if (Piece.Metadata.GetNumShaderMaps() > 0)
		{
			FShaderLibraryStageMetadata& Published = Output.StageViews.AddDefaulted_GetRef();
			Published.Name = Stage.Name;
			Published.FormatName = Stage.FormatName;
			Published.Destination = Destinations[StageIndex];
			Published.ChunkId = Stage.ChunkId;
			Published.State = MoveTemp(Piece);
		}
	}
	return true;
}

/**
 * Publishes the project's shaders as one library op per package library and an index op that lists them. A library
 * of Plan that is not dirty is not built. The index is written before the libraries, listing the previous ones too
 * and without the inputs, and again after them: a library that exists is always listed, and a cook that stops in
 * between publishes again. Plan is what PlanPackageShaderLibraries made from the same State, Source, Destinations,
 * IndexChunkDirectory, ChunkDirectories and MembersByLibrary. ChunkDirectories has the
 * FZenShaderLibraryOutput::ChunkDirectory of every library of MembersByLibrary, IndexChunkDirectory is that of the
 * index. StoredResources are the stored shaders that this cook holds.
 */
static bool PublishPackageShaderLibraries(FZenShaderCookState::FTarget& State, IShaderLibraryOplog& Oplog,
	const FShaderLibraryPublicationSource& Source, TConstArrayView<FString> Destinations,
	const FString& IndexChunkDirectory, const TMap<FString, FString>& ChunkDirectories,
	const TMap<FString, TArray<FShaderLibraryMember>>& MembersByLibrary, const FPackageLibraryPlan& Plan,
	const TMap<FIoHash, FCompositeBuffer>& StoredResources, FString& OutError)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(ZenShaders::PublishPackageLibraries);
	if (Plan.IsPublished())
	{
		TRACE_COUNTER_INCREMENT(ZenShaderPublicationInputHits);
		return true;
	}
	TRACE_COUNTER_INCREMENT(ZenShaderPublicationInputMisses);
	const FName FormatName = Source.FormatName;
	const FShaderLibraryIndex* Published = State.PublishedIndexes.Find(FormatName);
	const FShaderLibraryIndex Previous = Published ? *Published : FShaderLibraryIndex();

	FShaderLibraryIndex Index;
	Index.BaseLibraryName = Source.LibraryName;
	Index.Libraries = Plan.Live;
	Index.ResourceHeaderSize = Source.ResourceHeaderSize;
	for (const FShaderLibraryStageMetadata& Stage : Source.StageViews)
	{
		Index.Stages.Add({ Stage.Name, Stage.ChunkId });
	}
	if (!Index.Libraries.IsEmpty() || !Previous.Libraries.IsEmpty())
	{
		FShaderLibraryIndex Union = Index;
		Union.Libraries.Append(Previous.Libraries);
		Union.Libraries.Sort();
		Union.Libraries.SetNum(Algo::Unique(Union.Libraries));
		for (const FShaderLibraryIndexStage& Stage : Previous.Stages)
		{
			if (!Union.Stages.ContainsByPredicate([&Stage](const FShaderLibraryIndexStage& Listed) { return Listed.Name == Stage.Name; }))
			{
				Union.Stages.Add(Stage);
			}
		}
		if (!AppendShaderLibraryIndexOp(State, Oplog, FormatName, Union, IndexChunkDirectory, OutError))
		{
			return false;
		}
	}

	TArray<FShaderLibraryMember> DirtyMembers;
	for (const FString& Library : Plan.Dirty)
	{
		DirtyMembers.Append(MembersByLibrary.FindChecked(Library));
	}
	if (!LoadMemberShaderDescriptions(State, Oplog, DirtyMembers, OutError))
	{
		return false;
	}
	for (const FString& Library : Plan.Dirty)
	{
		const FString Key = MakeZenShaderLibraryOpKey(Library, FormatName);
		FZenShaderLibraryOutput Output;
		FCbPackage Operation;
		bool bUnchanged = false;
		if (!BuildPackageLibraryOutput(State, Library, MembersByLibrary.FindChecked(Library), Plan.LibraryInputs.FindChecked(Library),
				Source, Destinations, ChunkDirectories.FindChecked(Library), StoredResources, Output, OutError)
			|| !BuildZenShaderLibraryOp(Output, State.PublishedOps.Find(Key), Operation, bUnchanged, OutError))
		{
			TRACE_COUNTER_INCREMENT(ZenShaderBuildFailed);
			OutError = FString::Printf(TEXT("Cannot build shader library %s: %s"), *Key, *OutError);
			return false;
		}
		if (!bUnchanged && !AppendShaderLibraryOp(State, Oplog, Key, MoveTemp(Operation), OutError))
		{
			return false;
		}
	}
	for (const FString& Library : Previous.Libraries)
	{
		if (Algo::BinarySearch(Plan.Live, Library) == INDEX_NONE && !RetireShaderLibraryOp(State, Oplog, MakeZenShaderLibraryOpKey(Library, FormatName), OutError))
		{
			return false;
		}
	}
	if (Index.Libraries.IsEmpty())
	{
		if (State.PublishedIndexes.Contains(FormatName) && !RetireShaderLibraryIndexOp(State, Oplog, FormatName, OutError))
		{
			return false;
		}
	}
	else
	{
		Index.InputHash = Plan.IndexInputs;
		if (!AppendShaderLibraryIndexOp(State, Oplog, FormatName, Index, IndexChunkDirectory, OutError))
		{
			return false;
		}
	}
	TMap<FName, FPublishedPackage> Packages;
	for (const TPair<FString, TArray<FShaderLibraryMember>>& Pair : MembersByLibrary)
	{
		for (const FShaderLibraryMember& Member : Pair.Value)
		{
			Packages.Add(Member.PackageName, { Member.DescriptionHash, Pair.Key });
		}
	}
	State.PublishedPackages.Add(FormatName, MoveTemp(Packages));
	return true;
}

static void TickShaderCompilingManager(FCookDirector& Cooker, FTickStackData& StackData)
{
	UE_SCOPED_COOKTIMER_AND_DURATION(CookByTheBook_ShaderProcessAsync, DetailedCookStats::TickLoopShaderProcessAsyncResultsTimeSec);
	FShaderCooker::Get(Cooker).ProcessAsyncResults(StackData.Timer.GetActionTimeSlice());
}

} // namespace UE::Cook

void UE::Cook::FShaderCooker::TickRecompileShaderRequestsPrivate(FTickStackData& StackData)
{
	using namespace UE::Cook;

	// try to pull off a request
	FRecompileShaderRequest RecompileShaderRequest;
	bool bProcessedRequests = false;
	if (FCookInternalsAccess::GetPackageTracker(Cooker).RecompileRequests.Dequeue(&RecompileShaderRequest))
	{
		RecompileShaderRequest.Request->Recompile(FCookInternalsAccess::GetSandboxDirectory(Cooker, RecompileShaderRequest.PlatformName));
		RecompileShaderRequest.CompletionCallback(/*bCancelled*/ false);
		bProcessedRequests = true;
	}
	if (FCookInternalsAccess::GetPackageTracker(Cooker).RecompileRequests.HasItems())
	{
		RecompileRequestsPollable->Trigger(Cooker);
	}

	if (bProcessedRequests)
	{
		// Ask for GC to run again when we processed some shaders requests to ensure material get evicted and we don't keep their package open
		StackData.ResultFlags |= FCookDirector::COSR_RequiresGC | FCookDirector::COSR_RequiresGC_Periodic | FCookDirector::COSR_YieldTick;
	}
}

void UE::Cook::FShaderCooker::CancelPendingRecompileRequests(bool bInStopAcceptingNewRequests)
{
	using namespace UE::Cook;

	// Holding the accept lock across the drain guarantees nothing is enqueued between the last dequeue and the flag flip.
	FScopeLock AcceptLock(&RecompileRequestsAcceptLock);
	if (bInStopAcceptingNewRequests)
	{
		bAcceptingRecompileRequests = false;
	}

	FRecompileShaderRequest RecompileShaderRequest;
	while (FCookInternalsAccess::GetPackageTracker(Cooker).RecompileRequests.Dequeue(&RecompileShaderRequest))
	{
		RecompileShaderRequest.CompletionCallback(/*bCancelled*/ true);
	}
}


void UE::Cook::FShaderCooker::SaveGlobalShaderMapFiles(const TArrayView<const ITargetPlatform* const>& Platforms, bool bChangedOnly)
{
	LLM_SCOPE(ELLMTag::Shaders);
	check(!Cooker.IsCookingDLC()); // GlobalShaderMapFiles are not supported when cooking DLC
	check(IsInGameThread());
	for (const ITargetPlatform* TargetPlatform : Platforms)
	{
		const FString& PlatformName = TargetPlatform->PlatformName();
		UE_LOGF(LogCook, Display, "Compiling global%ls shaders for platform '%ls'",
			bChangedOnly ? TEXT(" changed") : TEXT(""), *PlatformName);
		GetShaderCookHost().RecompileGlobalShaders(PlatformName, bChangedOnly, FCookInternalsAccess::GetSandboxDirectory(Cooker, PlatformName));
	}
}

namespace UE::Cook
{

FGuid FShaderLibraryCollector::MessageType(TEXT("4DF3B36BBA2F4E04A846E894E24EB2C4"));

void FShaderLibraryCollector::ClientTick(FMPCollectorClientTickContext& Context)
{
	constexpr int32 NumLoopsPerWarning = 100;
	for (int32 NumMessages = 0; ; ++NumMessages)
	{
		// Maximum size for a message is 1GB. Caller will crash if we go over that.
		// Provide a maximum shader size of half that because CopyToCompactBinaryAndClear adds on additional
		// small amounts of data beyond the shader size limit.
		const int64 MaximumSize = UE::CompactBinaryTCP::MaxOSPacketSize / 2;

		bool bHasData;
		bool bRanOutOfRoom;
		FCbWriter Writer;
		Writer.BeginObject();
		Writer.SetName(RootObjectID);
		FShaderLibraryCooker::CopyToCompactBinaryAndClear(Writer, bHasData, bRanOutOfRoom, MaximumSize);
		if (bHasData)
		{
			Writer.EndObject();
			Context.AddMessage(Writer.Save().AsObject());
		}
		if (!bRanOutOfRoom)
		{
			break;
		}
		if (NumMessages > 0 && NumMessages % NumLoopsPerWarning == 0)
		{
			UE_LOGF(LogCook, Warning, "FShaderLibraryCollector::ClientTick has an unexpectedly high number of loops. Infinite loop?")
		}
	}
}

void FShaderLibraryCollector::ClientTickPackage(FMPCollectorClientTickPackageContext& Context)
{
	FZenShaderCookState* ZenShaderCookState = FShaderLibraryCookArtifact::GetZenShaderCookState(Cooker);
	if (!FShaderCooker::Get(Cooker).IsUsingZenShaderOutput() || !ZenShaderCookState)
	{
		return;
	}
	for (const FMPCollectorClientTickPackageContext::FPlatformData& PlatformData : Context.GetPlatformDatas())
	{
		if (PlatformData.CookResults == ECookResult::Invalid ||
			PlatformData.CookResults == ECookResult::NotAttempted ||
			!FShaderCooker::Get(Cooker).IsZenShaderTarget(PlatformData.TargetPlatform))
		{
			continue;
		}
		FZenShaderCookState::FTarget& State = ZenShaderCookState->Targets.FindOrAdd(PlatformData.TargetPlatform);
		const FIoHash Expected = State.AcceptedPackageDescriptions.FindRef(Context.GetPackageName());
		FCbWriter Writer;
		Writer.BeginObject();
		Writer << "expected" << Expected;
		Writer << "retained" << State.PackagesRetainedByWriter.Contains(Context.GetPackageName());
		Writer.EndObject();
		Context.AddPlatformMessage(PlatformData.TargetPlatform, Writer.Save().AsObject());
		State.AcceptedPackageDescriptions.Remove(Context.GetPackageName());
		State.PackagesRetainedByWriter.Remove(Context.GetPackageName());
	}
}

void FShaderLibraryCollector::ServerReceiveMessage(FMPCollectorServerMessageContext& Context, FCbObjectView Message)
{
	if (Context.HasPackageName() && Context.HasTargetPlatform())
	{
		FZenShaderCookState* ZenShaderCookState = FShaderLibraryCookArtifact::GetZenShaderCookState(Cooker);
		if (FShaderCooker::Get(Cooker).IsZenShaderTarget(Context.GetTargetPlatform()) && ZenShaderCookState)
		{
			FZenShaderCookState::FTarget& State = ZenShaderCookState->Targets.FindOrAdd(Context.GetTargetPlatform());
			RecordShaderLibrarySaveResult(State, Context.GetPackageName(),
				Message["expected"].AsHash(), Message["retained"].AsBool());
		}
		return;
	}
	bool bSuccessful = FShaderLibraryCooker::AppendFromCompactBinary(Message[RootObjectID]);
	UE_CLOGF(!bSuccessful, LogCook, Error,
		"Corrupt message received from CookWorker when replicating ShaderLibrary. Shaders will be missing from the cook.");
}

const TCHAR* TEXT_ShaderLibrary(TEXT("ShaderLibrary"));

FShaderLibraryCookArtifact::FShaderLibraryCookArtifact(FCookDirector& InCooker)
	: Cooker(InCooker)
{
}

FString FShaderLibraryCookArtifact::GetArtifactName() const
{
	return TEXT_ShaderLibrary;
}

FConfigFile FShaderLibraryCookArtifact::CalculateCurrentSettings(ICookInfo& CookInfo, const ITargetPlatform* TargetPlatform)
{
	FConfigFile Settings;
	const bool bEnabled = FShaderCooker::Get(Cooker).IsUsingShaderCodeLibrary();
	const bool bZen = bEnabled && FShaderCooker::Get(Cooker).IsZenShaderTarget(TargetPlatform);
	Settings.SetString(TEXT("ShaderLibraryOutput"), TEXT("Mode"),
		bEnabled ? (bZen ? TEXT("ZenChunks") : TEXT("Ordinary")) : TEXT("Disabled"));
	// The runtime header format, then what package ops commit for it and how the library ops are divided. A cook of
	// another schema is recooked in full, so one store never mixes two.
	Settings.SetString(TEXT("ShaderLibraryOutput"), TEXT("Schema"), bZen
		? *FString::Printf(TEXT("ZLH5.%u.%u"), ShaderLibraryDescriptionVersion, ShaderLibraryPublicationVersion) : TEXT(""));
	TArray<FName> Formats;
	if (bEnabled)
	{
		TargetPlatform->GetAllTargetedShaderFormats(Formats);
		Formats.Sort(FNameLexicalLess());
	}
	FString FormatList;
	for (FName Format : Formats)
	{
		if (!FormatList.IsEmpty()) { FormatList += TEXT(","); }
		FormatList += Format.ToString();
	}
	Settings.SetString(TEXT("ShaderLibraryOutput"), TEXT("Formats"), *FormatList);
	return Settings;
}

void FShaderLibraryCookArtifact::CompareSettings(Artifact::FCompareSettingsContext& Context)
{
	const FConfigFile& Previous = Context.GetPrevious();
	const FConfigFile& Current = Context.GetCurrent();
	FString CurrentMode = TEXT("Ordinary");
	Current.GetString(TEXT("ShaderLibraryOutput"), TEXT("Mode"), CurrentMode);
	if (Cooker.IsUsingZenStore() && CurrentMode != TEXT("Disabled")
		&& !Previous.FindSection(TEXT("ShaderLibraryOutput")))
	{
		// Pre-feature package commits have no producer hashes. An interrupted cook's
		// sidecars may omit producers, including when first resuming in ordinary mode.
		const FConfigFile PreviousGlobal = FCookInternalsAccess::LoadCookSettings(Cooker, Context.GetTargetPlatform(), TEXT("global"));
		bool bCookInProgress = false;
		if (PreviousGlobal.GetBool(TEXT("CookSettings"), TEXT("CookInProgress"), bCookInProgress) && bCookInProgress)
		{
			UE_LOGF(LogCook, Display,
				"Cook invalidated for platform %ls because the previous cook was interrupted before shader producer tracking was available. Rebuilding cooked output.",
				*Context.GetTargetPlatform()->PlatformName());
			Context.RequestFullRecook(true);
			return;
		}
	}
	// Older cooks have no output-mode record. Do not invalidate a disabled library,
	// but still detect an ordinary-to-Zen transition when enabling Zen output.
	FString PreviousMode = CurrentMode == TEXT("Disabled") ? TEXT("Disabled") : TEXT("Ordinary");
	Previous.GetString(TEXT("ShaderLibraryOutput"), TEXT("Mode"), PreviousMode);
	if (PreviousMode != CurrentMode)
	{
		const bool bOutputModeSwitch = (PreviousMode == TEXT("Ordinary") && CurrentMode == TEXT("ZenChunks"))
			|| (PreviousMode == TEXT("ZenChunks") && CurrentMode == TEXT("Ordinary"));
		Context.RequestInvalidate(bOutputModeSwitch);
		Context.RequestFullRecook(!bOutputModeSwitch);
		return;
	}
	// No shader-specific settings existed in the older cook to compare.
	if (!Previous.FindSection(TEXT("ShaderLibraryOutput")))
	{
		return;
	}
	FString PreviousSchema, CurrentSchema, PreviousFormats, CurrentFormats;
	Previous.GetString(TEXT("ShaderLibraryOutput"), TEXT("Schema"), PreviousSchema);
	Current.GetString(TEXT("ShaderLibraryOutput"), TEXT("Schema"), CurrentSchema);
	Previous.GetString(TEXT("ShaderLibraryOutput"), TEXT("Formats"), PreviousFormats);
	Current.GetString(TEXT("ShaderLibraryOutput"), TEXT("Formats"), CurrentFormats);
	if (PreviousSchema != CurrentSchema || PreviousFormats != CurrentFormats)
	{
		Context.RequestFullRecook(true);
	}
}

void FShaderLibraryCookArtifact::OnInvalidate(const ITargetPlatform* TargetPlatform)
{
	FCookSavePackageContext& SaveContext = *FCookInternalsAccess::FindSaveContext(Cooker, TargetPlatform);
	ICookedPackageWriter* Writer = SaveContext.PackageWriter;
	ICookedPackageWriter::FCookStoreInfo Host;
	UE_CLOGF(!Writer->GetCookStoreInfo(Host), LogCook, Fatal, "Switching shader output requires an external cook store");
	ICookArtifactView& Reader = *SaveContext.ArtifactReader;
	const FString Root = FCookInternalsAccess::GetSandboxDirectory(Cooker, TargetPlatform->PlatformName());
	TSet<FName> Owners;
	TSet<FString> ShaderFiles;
	struct FShaderOutputVisitor : IPlatformFile::FDirectoryVisitor
	{
		ICookArtifactView& Reader;
		TSet<FName>& Owners;
		TSet<FString>& Files;
		FShaderOutputVisitor(ICookArtifactView& InReader, TSet<FName>& InOwners, TSet<FString>& InFiles)
			: Reader(InReader), Owners(InOwners), Files(InFiles) {}
		virtual bool Visit(const TCHAR* Filename, bool bIsDirectory) override
		{
			if (bIsDirectory) { return true; }
			const FString Name = FPaths::GetCleanFilename(Filename);
			const bool bAssetInfo = (Name.StartsWith(TEXT("ShaderAssetInfo-")) || Name.StartsWith(TEXT("ShaderAssetInfo_CookCache-")))
				&& Name.EndsWith(TEXT(".assetinfo.json"));
			// EndCook can still list a loose sidecar removed by an interrupted invalidation.
			if (bAssetInfo && Reader.FileExists(Filename))
			{
				// Completed older ordinary cooks identify producers in these existing Stage/CookCache sidecars.
				TUniquePtr<FArchive> Input(Reader.CreateFileReader(Filename));
				FSerializedShaderArchive Metadata;
				const bool bReadOwners = Input && Metadata.LoadAssetInfo(Input.Get(), ShaderCodeArchive::ECookShaderLibrarySource::PreviousIncremental);
				UE_CLOGF(!bReadOwners, LogCook, Fatal, "Cannot read shader ownership for output-mode switch: %ls", Filename);
				for (const auto& Pair : Metadata.GetShaderMapAssetAssociations().ViewAssets())
				{
					if (!Pair.Key.IsNone() && !Pair.Value.ShaderMaps.IsEmpty()) { Owners.Add(Pair.Key); }
				}
			}
			const bool bCodeArchive = (Name.StartsWith(TEXT("ShaderArchive")) || Name.StartsWith(TEXT("ShaderCode")))
				&& (Name.EndsWith(TEXT(".ushaderbytecode")) || Name.EndsWith(TEXT(".ucacheshaderbytecode")));
			const bool bTypeInfo = Name.StartsWith(TEXT("ShaderTypeInfo")) && Name.EndsWith(TEXT(".stinfo"));
			if (bAssetInfo || bCodeArchive || bTypeInfo)
			{
				Files.Add(Filename);
			}
			return true;
		}
	} Visitor(Reader, Owners, ShaderFiles);
	const bool bScannedOutputs = Reader.IterateDirectoryRecursively(*Root, Visitor);
	UE_CLOGF(!bScannedOutputs, LogCook, Fatal, "Cannot enumerate shader ownership for output-mode switch under %ls", *Root);

	TArray<FName> Packages;
	Writer->GetEntries([&](TArrayView<const FPackageStoreEntryResource> Entries, TArrayView<const IPackageStoreWriter::FOplogCookInfo>)
	{
		for (const FPackageStoreEntryResource& Entry : Entries)
		{
			if (!Entry.ShaderMapHashes.IsEmpty() || Owners.Contains(Entry.PackageName))
			{
				Packages.Add(Entry.PackageName);
			}
		}
	});
	TUniquePtr<UE::FZenStoreHttpClient> Client = MakeUnique<UE::FZenStoreHttpClient>(Host.HostName, Host.HostPort);
	Client->InitializeReadOnly(Host.ProjectId, Host.OplogId);
	TIoStatusOr<FCbObject> Snapshot = Client->GetOplog(false, TEXTVIEW("key,type")).Get();
	UE_CLOGF(!Snapshot.IsOk(), LogCook, Fatal, "Cannot read selected oplog for shader output-mode switch");

	// Retire package outputs before removing their ownership metadata or advancing CookSettings.
	// A stopped cook then retries through normal missing-output handling, with no transition journal.
	for (FName PackageName : Packages)
	{
		const TIoStatusOr<uint64> Result = Writer->AppendCookArtifact(MakeShaderLibraryRetirementOp(PackageName.ToString().ToLower()));
		UE_CLOGF(!Result.IsOk(), LogCook, Fatal, "Cannot invalidate shader-producing package %ls: %ls",
			*PackageName.ToString(), *Result.Status().ToString());
	}
	Writer->RemoveCookedPackages(Packages);
	for (FName PackageName : Packages)
	{
		if (FPackageData* Package = FCookInternalsAccess::GetPackageDatas(Cooker).FindPackageDataByPackageName(PackageName))
		{
			Package->ClearCookResults(TargetPlatform);
			if (FRuntimeDependencyCache* Cache = FCookInternalsAccess::GetRuntimeDependencyCache(Cooker)) { Cache->RemoveEntry(Package, TargetPlatform); }
		}
	}
	for (FCbFieldView Entry : Snapshot.ValueOrDie()["entries"].AsArrayView())
	{
		if (Entry["type"].AsString() == UTF8TEXTVIEW("ShaderLibrary") || Entry["type"].AsString() == ShaderLibraryIndexOpType)
		{
			const FString Key(Entry["key"].AsString());
			const TIoStatusOr<uint64> Result = Writer->AppendCookArtifact(MakeShaderLibraryRetirementOp(Key));
			UE_CLOGF(!Result.IsOk(), LogCook, Fatal, "Cannot invalidate shader library %ls: %ls", *Key, *Result.Status().ToString());
		}
	}
	for (const FString& Filename : ShaderFiles)
	{
		Reader.Delete(*Filename);
		UE_CLOGF(Reader.FileExists(*Filename), LogCook, Fatal, "Cannot remove invalidated shader output %ls", *Filename);
	}
	CleanIntermediateFiles(TargetPlatform);
	UE_LOGF(LogCook, Display, "Shader output mode changed: invalidated %d shader-producing packages; unrelated package outputs retained",
		Packages.Num());
}

void FShaderLibraryCookArtifact::OnFullRecook(const ITargetPlatform* TargetPlatform)
{
	CleanIntermediateFiles(TargetPlatform);
}

void FShaderLibraryCookArtifact::CleanIntermediateFiles(const ITargetPlatform* TargetPlatform)
{
	TArray<FName> ShaderFormats;
	TargetPlatform->GetAllTargetedShaderFormats(ShaderFormats);
	if (ShaderFormats.Num() > 0)
	{
		FShaderLibraryCooker::CleanDirectories(ShaderFormats);
	}
}

void FShaderLibraryCookArtifact::UpdateOplogPackages(Artifact::FUpdateOplogPackagesContext& Context)
{
	const bool bZenShaderTarget = FShaderCooker::Get(Cooker).IsZenShaderTarget(Context.GetTargetPlatform());
	if (bZenShaderTarget && ZenShaderCookState
		&& ZenShaderCookState->Targets.FindOrAdd(Context.GetTargetPlatform()).bPopulationFailed)
	{
		// Population already reported a cook error. No effective metadata is available
		// for dependent reference tracking, pruning, or publication on this target.
		return;
	}
	// A Zen shader target builds its library state from the descriptions of the packages recorded below.
	if (!bZenShaderTarget && FShaderLibraryCooker::IsShaderLibraryEnabled())
	{
		FShaderLibraryCooker::UpdateOplogPackages(Context);
	}
	if (bZenShaderTarget && ZenShaderCookState)
	{
		FZenShaderCookState::FTarget& State = ZenShaderCookState->Targets.FindOrAdd(Context.GetTargetPlatform());
		if (State.PackageLibrariesPhase == EPackageLibrariesPhase::Read)
		{
			State.PackageLibrariesPhase = EPackageLibrariesPhase::PackagesCollected;
		}
		State.PackageReferences.Reset();
		State.PackageReferences.Reserve(Context.GetOplogPackages().Num());
		for (const auto& Pair : Context.GetOplogPackages())
		{
			// A package cooked in another session, such as the base game of a DLC cook, counts as cooked here but was not
			// saved by this session, so it has no shader capture to accept.
			bool bCurrent = Pair.Value.WasIncrementallyCooked() && !State.PackagesRetainedByWriter.Contains(Pair.Key);
			if (bCurrent)
			{
				const FPackageData* Package = FCookInternalsAccess::GetPackageDatas(Cooker).FindPackageDataByPackageName(Pair.Key);
				const FPackagePlatformData* PlatformData = Package ? Package->FindPlatformData(Context.GetTargetPlatform()) : nullptr;
				bCurrent = !PlatformData || PlatformData->GetWhereCooked() == EWhereCooked::ThisSession;
			}
			State.PackageReferences.Add(Pair.Key, FZenShaderCookState::FTarget::FPackageReference
				{ Pair.Value.GetReferenceType(), bCurrent });
		}
		TArray<FPackageData*> Successful;
		TArray<FPackageData*> Failed;
		FCookInternalsAccess::GetPackageDatas(Cooker).GetCommittedPackagesForPlatform(Context.GetTargetPlatform(), Successful, Failed);
		State.FailedCurrentPackages.Reset();
		State.FailedCurrentPackages.Reserve(Failed.Num());
		for (FPackageData* Package : Failed)
		{
			ApplyShaderLibraryCommitResult(State, Package->GetPackageName(),
				Package->GetCookResults(Context.GetTargetPlatform()));
		}
	}
}

} // namespace UE::Cook

void UE::Cook::FShaderCooker::RegisterShaderLibraryIncrementalCookArtifact(FBeginCookContext& BeginContext)
{
	UE_SCOPED_COOKTIMER(RegisterShaderLibraryIncrementalCookArtifact);
	if (!ShaderLibraryArtifact)
	{
		ShaderLibraryArtifact = new FShaderLibraryCookArtifact(Cooker);
		TRefCountPtr<ICookArtifact> RefCounter(ShaderLibraryArtifact);
		Cooker.RegisterArtifact(ShaderLibraryArtifact);
		// We keep a raw pointer and rely on RegisterArtifact holding the reference.
		check(RefCounter.GetRefCount() > 1);
	}
	ShaderLibraryArtifact->ResetZenShaderCookState(IsUsingZenShaderOutput());
}

void UE::Cook::FShaderCooker::ResolveShaderLibraryOutputMode(FBeginCookContext& BeginContext)
{
	bZenChunksShaderOutput = false;
	const bool bForced = FParse::Param(FCommandLine::Get(), TEXT("cook.ZenShaderLibraries"))
		|| FParse::Param(FCommandLine::Get(), TEXT("ZenShaderLibraries")); // Compatibility alias.
	TArray<const ITargetPlatform*> RequestedTargets;
	TArray<const ITargetPlatform*> UnrequestedTargets;
	for (const ITargetPlatform* TargetPlatform : BeginContext.TargetPlatforms)
	{
		bool bPlatformRequested = false;
		FConfigCacheIni* PlatformConfig = FConfigCacheIni::ForPlatform(FName(TargetPlatform->IniPlatformName()));
		if (PlatformConfig)
		{
			PlatformConfig->GetBool(TEXT("DevOptions.Shaders"), TEXT("ZenShaderLibraries"), bPlatformRequested, GEngineIni);
		}
		if (bPlatformRequested || bForced)
		{
			RequestedTargets.Add(TargetPlatform);
		}
		else
		{
			UnrequestedTargets.Add(TargetPlatform);
		}
	}
	TArray<const ITargetPlatform*> ZenTargets;
	TArray<FString> RequestedWithoutShaderFormats;
	for (const ITargetPlatform* TargetPlatform : RequestedTargets)
	{
		if (HasShaderFormats(TargetPlatform))
		{
			ZenTargets.Add(TargetPlatform);
		}
		else
		{
			RequestedWithoutShaderFormats.Add(TargetPlatform->PlatformName());
		}
	}
	if (!RequestedWithoutShaderFormats.IsEmpty() && !Cooker.IsCookWorkerMode())
	{
		UE_LOGF(LogCook, Display, "ZenShaderLibraries is not used for targets without shader formats: %ls",
			*FString::Join(RequestedWithoutShaderFormats, TEXT(", ")));
	}
	if (ZenTargets.IsEmpty())
	{
		return;
	}
	if (Algo::AnyOf(UnrequestedTargets, &HasShaderFormats))
	{
		UE_LOGF(LogCook, Fatal, "ZenShaderLibraries shader output must be selected consistently for every target in one cook");
	}
	if (!Cooker.IsCoordinatorCookByTheBook() || !IsUsingShaderCodeLibrary() || !FCookInternalsAccess::IsDependencyTrackingEnabled(Cooker)
		|| FCookInternalsAccess::IsSkippingSave(Cooker) || GetDefault<UProjectPackagingSettings>()->bSharedMaterialNativeLibraries)
	{
		UE_LOGF(LogCook, Fatal, "ZenShaderLibraries requires writable cook-by-the-book saves, shader sharing, incremental dependencies, and nonnative shader libraries");
	}
	for (const ITargetPlatform* TargetPlatform : ZenTargets)
	{
		FCookSavePackageContext& SaveContext = FCookInternalsAccess::FindOrCreateSaveContext(Cooker, TargetPlatform);
		ICookedPackageWriter::FCookStoreInfo StoreInfo;
		// A read-only cook is allowed: it publishes nothing, so it does not need write access.
		if (!SaveContext.PackageWriterCapabilities.bShaderMapDependencies
			|| !SaveContext.PackageWriter->GetCookStoreInfo(StoreInfo))
		{
			UE_LOGF(LogCook, Fatal, "ZenShaderLibraries requires a Zen package writer for target %ls", *TargetPlatform->PlatformName());
		}
	}
	bZenChunksShaderOutput = true;
}

void UE::Cook::FShaderCooker::BeginCookStartShaderCodeLibrary(FBeginCookContext& BeginContext)
{
	UE_SCOPED_COOKTIMER(BeginCookStartShaderCodeLibrary);
	const UProjectPackagingSettings* const PackagingSettings = GetDefault<UProjectPackagingSettings>();
	if (IsUsingShaderCodeLibrary())
	{
		if (IsUsingZenShaderOutput())
		{
			InitShaderLibraryCookingWithoutCodeFiles(FCookInternalsAccess::GetAllContextArtifactReader(Cooker));
		}
		else
		{
			FShaderLibraryCooker::InitForCooking(PackagingSettings->bSharedMaterialNativeLibraries, FCookInternalsAccess::GetAllContextArtifactReader(Cooker));
		}

		bool bAllPlatformsNeedStableKeys = false;
		// support setting without Hungarian prefix for the compatibility, but allow newer one to override
		GConfig->GetBool(TEXT("DevOptions.Shaders"), TEXT("NeedsShaderStableKeys"), bAllPlatformsNeedStableKeys, GEngineIni);
		GConfig->GetBool(TEXT("DevOptions.Shaders"), TEXT("bNeedsShaderStableKeys"), bAllPlatformsNeedStableKeys, GEngineIni);

		// See if we desire stable keys in DLC, PSO manual cache in DLC is not supported, so they are disabled by default
		// They have other uses so allow them to be optionally enabled
		bool bAllowShaderStableKeysInDLC = false;
		GConfig->GetBool(TEXT("DevOptions.Shaders"), TEXT("bAllowShaderStableKeysInDLC"), bAllowShaderStableKeysInDLC, GEngineIni);
		bAllPlatformsNeedStableKeys = bAllPlatformsNeedStableKeys && (!Cooker.IsCookingDLC() || bAllowShaderStableKeysInDLC);

		for (const ITargetPlatform* TargetPlatform : BeginContext.TargetPlatforms)
		{
			// Find out if this platform requires stable shader keys, by reading the platform setting file.
			// Stable shader keys are needed if we are going to create a PSO cache.
			bool bNeedShaderStableKeys = bAllPlatformsNeedStableKeys;
			FConfigFile PlatformIniFile;
			FConfigCacheIni::LoadLocalIniFile(PlatformIniFile, TEXT("Engine"), true, *TargetPlatform->IniPlatformName());
			PlatformIniFile.GetBool(TEXT("DevOptions.Shaders"), TEXT("NeedsShaderStableKeys"), bNeedShaderStableKeys);
			PlatformIniFile.GetBool(TEXT("DevOptions.Shaders"), TEXT("bNeedsShaderStableKeys"), bNeedShaderStableKeys);

			bool bNeedsDeterministicOrder = PackagingSettings->bDeterministicShaderCodeOrder;
			FConfigFile PlatformGameIniFile;
			FConfigCacheIni::LoadLocalIniFile(PlatformGameIniFile, TEXT("Game"), true, *TargetPlatform->IniPlatformName());
			PlatformGameIniFile.GetBool(TEXT("/Script/UnrealEd.ProjectPackagingSettings"), TEXT("bDeterministicShaderCodeOrder"), bNeedsDeterministicOrder);

			TArray<FName> ShaderFormats;
			TargetPlatform->GetAllTargetedShaderFormats(ShaderFormats);
			TArray<FShaderLibraryCooker::FShaderFormatDescriptor> ShaderFormatsWithStableKeys;
			for (FName& Format : ShaderFormats)
			{
				FShaderLibraryCooker::FShaderFormatDescriptor NewDesc;
				NewDesc.ShaderFormat = Format;
				NewDesc.bNeedsStableKeys = bNeedShaderStableKeys;
				NewDesc.bNeedsDeterministicOrder = bNeedsDeterministicOrder;
				ShaderFormatsWithStableKeys.Push(NewDesc);
			}

			if (ShaderFormats.Num() > 0)
			{
				FShaderLibraryCooker::CookShaderFormats(ShaderFormatsWithStableKeys);
			}
		}

		Cooker.RegisterCollector(new FShaderLibraryCollector(Cooker));
	}

	const EProcessType ProcessType = Cooker.GetProcessType();
	if (ProcessType != EProcessType::SingleProcess)
	{
		if (IMPCollector* Collector = GetShaderCookHost().CreateShaderStatsCollector(ProcessType == EProcessType::Coordinator))
		{
			Cooker.RegisterCollector(Collector);
		}
	}
}

void UE::Cook::FShaderCooker::BeginCookFinishShaderCodeLibrary(FBeginCookContext& BeginContext)
{
	UE_SCOPED_COOKTIMER(BeginCookFinishShaderCodeLibrary);
	check(Cooker.IsCoordinatorCookByTheBook()); // CookByTheBook only for now

	// Generate the AutogenShaderHeaders.usd files for every shader platforms we are about to cook. Those files can be hashed and used
	// in dependencies so they need to be present. Only do this for the coordinator.
	bool bIsCookWorker = Cooker.IsCookWorkerMode();
	if (!bIsCookWorker && AllowShaderCompiling())
	{
		GenerateAutogenShaderHeadersForAllShaderFormats(BeginContext.TargetPlatforms);
	}

	// Saving the global shader library writes to the cooked output, which a read-only cook must not modify.
	const bool bAnyReadOnly = Algo::AnyOf(BeginContext.TargetPlatforms, [this](const ITargetPlatform* TargetPlatform)
		{
			return FCookInternalsAccess::FindOrCreateSaveContext(Cooker, TargetPlatform).PackageWriterCapabilities.bReadOnly;
		});

	// don't resave the global shader map files in dlc
	if (!bIsCookWorker && !Cooker.IsCookingDLC() && !bAnyReadOnly
		&& !EnumHasAnyFlags(FCookInternalsAccess::GetCookByTheBookOptions(Cooker).StartupOptions, ECookByTheBookOptions::ForceDisableSaveGlobalShaders))
	{
		OpenGlobalShaderLibrary();

		// make sure global shaders are up to date!
		SaveGlobalShaderMapFiles(BeginContext.TargetPlatforms, /*bChangedOnly*/ true);

		SaveAndCloseGlobalShaderLibrary();
	}

	// Open the shader code library for the current project or the current DLC pack, depending on which we are cooking
	FString LibraryName = GetProjectShaderLibraryName();
	check(!LibraryName.IsEmpty());
	OpenShaderLibrary(LibraryName);
}

void UE::Cook::FShaderCooker::RegisterShaderChunkDataGenerator()
{
	check(!Cooker.IsCookWorkerMode());
	// add shader library and PSO cache chunkers
	FString LibraryName = GetProjectShaderLibraryName();
	for (const ITargetPlatform* TargetPlatform : FCookInternalsAccess::GetPlatformManager(Cooker).GetSessionPlatforms())
	{
		FAssetRegistryGenerator& RegistryGenerator = *(FCookInternalsAccess::GetPlatformManager(Cooker).GetPlatformData(TargetPlatform)->RegistryGenerator);
		RegistryGenerator.RegisterChunkDataGenerator(MakeShared<FShaderLibraryChunkDataGenerator>(Cooker, TargetPlatform));
		RegistryGenerator.RegisterChunkDataGenerator(MakeShared<FPipelineCacheChunkDataGenerator>(TargetPlatform, LibraryName));
	}
}

FString UE::Cook::FShaderCooker::GetProjectShaderLibraryName() const
{
	static FString ShaderLibraryName = [this]()
		{
			FString OverrideShaderLibraryName;
			if (FParse::Value(FCommandLine::Get(), TEXT("OverrideShaderLibraryName="), OverrideShaderLibraryName))
			{
				return OverrideShaderLibraryName;
			}

			if (!Cooker.IsCookingDLC())
			{
				FString Result = FApp::GetProjectName();
				if (Result.IsEmpty())
				{
					Result = TEXT("UnrealGame");
				}
				return Result;
			}
			else
			{
				return FCookInternalsAccess::GetCookByTheBookOptions(Cooker).DlcName;
			}
		}();
	return ShaderLibraryName;
}

/**
 * Names each published input that a read reported as unreadable, and warns once for the target. The cook takes those
 * inputs as not published: it saves their packages again and publishes over them.
 */
static void LogUnreadableShaderLibraryInputs(const ITargetPlatform* TargetPlatform, TConstArrayView<UE::Cook::FUnreadableShaderLibraryInput> Unreadable)
{
	if (Unreadable.IsEmpty())
	{
		return;
	}
	for (const UE::Cook::FUnreadableShaderLibraryInput& Input : Unreadable)
	{
		UE_LOGF(LogCook, Display, "Published Zen shader library input %ls of %ls is unreadable: %ls",
			*Input.Key, *TargetPlatform->PlatformName(), *Input.Reason);
	}
	UE::Cook::LogCookerMessage(FString::Printf(TEXT("%d published Zen shader library inputs of %ls are unreadable and are published again; the first is %ls"),
		Unreadable.Num(), *TargetPlatform->PlatformName(), *Unreadable[0].Key), EMessageSeverity::Warning);
}

void UE::Cook::FShaderCooker::PrimeZenShaderIncrementalState(FBeginCookContext& BeginContext)
{
	FZenShaderCookState* ZenShaderCookState = FShaderLibraryCookArtifact::GetZenShaderCookState(Cooker);
	if (!IsUsingZenShaderOutput() || Cooker.IsCookWorkerMode() || !ZenShaderCookState)
	{
		return;
	}
	const FString LibraryName = GetProjectShaderLibraryName();
	for (const ITargetPlatform* TargetPlatform : BeginContext.TargetPlatforms)
	{
		// Primed state serves only incremental reuse decisions, and FinishPopulateShaderLibrary reads the oplog
		// itself when nothing was primed.
		if (!IsZenShaderTarget(TargetPlatform)
			|| !FCookInternalsAccess::GetPlatformManager(Cooker).GetPlatformData(TargetPlatform)->bAllowIncrementalResults)
		{
			continue;
		}
		FZenShaderCookState::FTarget& State = ZenShaderCookState->Targets.FindOrAdd(TargetPlatform);
		ICookedPackageWriter& Writer = FCookInternalsAccess::FindOrCreatePackageWriter(Cooker, TargetPlatform);
		FString Error;
		// Only the project's libraries are read; the writer already loaded the package records.
		IShaderLibraryOplog* Oplog = FindOrOpenShaderLibraryOplog(State, Cooker, TargetPlatform, Error);
		TArray<FUnreadableShaderLibraryInput> Unreadable;
		if (!Oplog || !ReadPublishedPackageLibraries(State, *Oplog, LibraryName, GetShaderFormatAndPlatformNames(TargetPlatform), Unreadable, Error))
		{
			LogCookerMessage(FString::Printf(TEXT("Cannot load prior Zen shader input for %ls: %ls"),
				*TargetPlatform->PlatformName(), *Error), EMessageSeverity::Error);
			continue;
		}
		LogUnreadableShaderLibraryInputs(TargetPlatform, Unreadable);
		Writer.GetEntries([&](TArrayView<const FPackageStoreEntryResource> Entries,
			TArrayView<const IPackageStoreWriter::FOplogCookInfo> /*CookInfos*/)
		{
			CollectPublishedShaderPackagePresence(State, Entries);
		});
		State.PackageLibrariesPhase = EPackageLibrariesPhase::Primed;
		// A capacity hint only; early validation still proves package identity.
		State.AvailableDescriptions.Reserve(State.PackagesWithShaderMaps.Num());
	}
}

/**
 * Whether the package libraries published a package as it is committed now, so that its save can be skipped.
 * Description is what the package committed, with its hash; null for a package that committed none.
 * PackageLibrary is the library that the package belongs to now: the stored shaders are kept by the library that
 * published them, so a package that belonged to another one is saved again.
 */
static bool IsPackagePublishedAsCommitted(const UE::Cook::FZenShaderCookState::FTarget& State, FName PackageName,
	const FShaderLibraryCaptureOutput* Description, const FIoHash& DescriptionHash, const FString& BaseLibraryName, const FString& PackageLibrary)
{
	using namespace UE::Cook;
	// A package has one description: a format that published it with another one is out of date.
	for (const TPair<FName, TMap<FName, FPublishedPackage>>& Format : State.PublishedPackages)
	{
		const FPublishedPackage* Published = Format.Value.Find(PackageName);
		if (Published && Published->DescriptionHash != DescriptionHash)
		{
			return false;
		}
	}
	if (!Description)
	{
		// A package that saved no shader maps commits no description.
		return !State.PackagesWithShaderMaps.Contains(PackageName);
	}
	for (const FShaderLibraryCapturedMap& Map : Description->Maps)
	{
		const TMap<FName, FPublishedPackage>* Packages = Map.LibraryName == BaseLibraryName ? State.PublishedPackages.Find(Map.FormatName) : nullptr;
		const FPublishedPackage* Published = Packages ? Packages->Find(PackageName) : nullptr;
		if (!Published || !Published->Holds(DescriptionHash, PackageLibrary))
		{
			return false;
		}
	}
	return true;
}

bool UE::Cook::FShaderCooker::IsZenShaderDescriptionReusable(const ITargetPlatform* TargetPlatform,
	FName PackageName, const FIncrementalCookAttachments& Attachments) const
{
	if (!IsZenShaderTarget(TargetPlatform))
	{
		return true;
	}
	FZenShaderCookState* ZenShaderCookState = FShaderLibraryCookArtifact::GetZenShaderCookState(Cooker);
	FZenShaderCookState::FTarget* State = ZenShaderCookState
		? ZenShaderCookState->Targets.Find(TargetPlatform) : nullptr;
	if (!State || State->PackageLibrariesPhase != EPackageLibrariesPhase::Primed)
	{
		return false;
	}
	const FCbObject* Description = FindShaderLibraryDescription(Attachments.AdditionalAttachments);
	if (!Description)
	{
		// Without a description no library is asked for: most packages of a cook take this way.
		return IsPackagePublishedAsCommitted(*State, PackageName, nullptr /* Description */, FIoHash() /* DescriptionHash */,
			FString() /* BaseLibraryName */, FString() /* PackageLibrary */);
	}
	FShaderLibraryCaptureOutput Captured;
	// A description always has shader maps: a save without any commits none.
	if (!ParseShaderLibraryDescription(Description->AsView(), Captured)
		|| Captured.PackageName != PackageName || Captured.Maps.IsEmpty())
	{
		return false;
	}
	const FIoHash DescriptionHash = Description->GetHash();
	const FString LibraryName = GetProjectShaderLibraryName();
	const FString PackageLibrary = MakePackageShaderLibraryName(LibraryName, PackageName, SplitsShaderLibrariesByPlugin(Cooker));
	if (!IsPackagePublishedAsCommitted(*State, PackageName, &Captured, DescriptionHash, LibraryName, PackageLibrary))
	{
		return false;
	}
	State->AvailableDescriptions.Add(PackageName, {DescriptionHash, MoveTemp(Captured)});
	return true;
}

void UE::Cook::FShaderCooker::OpenGlobalShaderLibrary()
{
	const bool bCacheShaderLibraries = IsUsingShaderCodeLibrary();
	if (bCacheShaderLibraries)
	{
		const TCHAR* GlobalShaderLibName = TEXT("Global");

		// The shader code library directory doesn't matter while cooking
		FShaderLibraryCooker::BeginCookingLibrary(GlobalShaderLibName);
	}
}

void UE::Cook::FShaderCooker::OpenShaderLibrary(FString const& Name)
{
	const bool bCacheShaderLibraries = IsUsingShaderCodeLibrary();
	if (bCacheShaderLibraries)
	{
		// The shader code library directory doesn't matter while cooking
		FShaderLibraryCooker::BeginCookingLibrary(Name);
	}
}

void UE::Cook::FShaderCooker::CreatePipelineCache(const ITargetPlatform* TargetPlatform, const FString& LibraryName)
{
	// make sure we have a registry generated for all the platforms 
	const FString TargetPlatformName = TargetPlatform->PlatformName();
	TArray<FString>* SCLCSVPaths = OutSCLCSVPaths.Find(FName(TargetPlatformName));
	if (SCLCSVPaths && SCLCSVPaths->Num())
	{
		TArray<FName> ShaderFormats;
		TargetPlatform->GetAllTargetedShaderFormats(ShaderFormats);
		for (FName ShaderFormat : ShaderFormats)
		{
			const FString StablePCDir = FPaths::ProjectDir() / TEXT("Build") / TargetPlatform->IniPlatformName() / TEXT("PipelineCaches");
			// look for the new binary format for stable pipeline cache - spc
			const FString StablePCBinary = StablePCDir / FString::Printf(TEXT("*%s_%s.spc"), *LibraryName, *ShaderFormat.ToString());

			bool bBinaryStablePipelineCacheFilesFound = [&StablePCBinary]()
				{
					TArray<FString> ExpandedFiles;
					IFileManager::Get().FindFilesRecursive(ExpandedFiles, *FPaths::GetPath(StablePCBinary), *FPaths::GetCleanFilename(StablePCBinary), true, false, false);
					return ExpandedFiles.Num() > 0;
				}();

			// for now, also look for the older *stablepc.csv or *stablepc.csv.compressed
			const FString StablePCTextual = StablePCDir / FString::Printf(TEXT("*%s_%s.stablepc.csv"), *LibraryName, *ShaderFormat.ToString());
			const FString StablePCTextualCompressed = StablePCTextual + TEXT(".compressed");

			bool bTextualStablePipelineCacheFilesFound = [&StablePCTextual, &StablePCTextualCompressed]()
				{
					TArray<FString> ExpandedFiles;
					IFileManager::Get().FindFilesRecursive(ExpandedFiles, *FPaths::GetPath(StablePCTextual), *FPaths::GetCleanFilename(StablePCTextual), true, false, false);
					IFileManager::Get().FindFilesRecursive(ExpandedFiles, *FPaths::GetPath(StablePCTextualCompressed), *FPaths::GetCleanFilename(StablePCTextualCompressed), true, false, false);
					return ExpandedFiles.Num() > 0;
				}();

			// because of the compute shaders that are cached directly from stable shader keys files, we need to run this also if we have stable keys (which is pretty much always)
			static const IConsoleVariable* CVarIncludeComputePSOsDuringCook = IConsoleManager::Get().FindConsoleVariable(TEXT("r.ShaderPipelineCacheTools.IncludeComputePSODuringCook"));
			const bool bIncludeComputePSOsDuringCook = CVarIncludeComputePSOsDuringCook && CVarIncludeComputePSOsDuringCook->GetInt() >= 1;
			if (!bBinaryStablePipelineCacheFilesFound && !bTextualStablePipelineCacheFilesFound && !bIncludeComputePSOsDuringCook)
			{
				UE_LOGF(LogCook, Display, "---- NOT Running UShaderPipelineCacheToolsCommandlet for platform %ls  shader format %ls, no files found at %ls, and either no stable keys or not including compute PSOs during the cook", *TargetPlatformName, *ShaderFormat.ToString(), *StablePCDir);
			}
			else
			{
				UE_LOGF(LogCook, Display, "---- Running UShaderPipelineCacheToolsCommandlet for platform %ls  shader format %ls", *TargetPlatformName, *ShaderFormat.ToString());

				const FString OutFilename = FString::Printf(TEXT("%s_%s.stable.upipelinecache"), *LibraryName, *ShaderFormat.ToString());
				const FString PCUncookedPath = FPaths::ProjectDir() / TEXT("Content") / TEXT("PipelineCaches") / TargetPlatform->IniPlatformName() / OutFilename;

				if (IFileManager::Get().FileExists(*PCUncookedPath))
				{
					UE_LOGF(LogCook, Warning, "Deleting %ls, cooked data doesn't belong here.", *PCUncookedPath);
					IFileManager::Get().Delete(*PCUncookedPath, false, true);
				}

				const FString PCCookedPath = FCookInternalsAccess::ConvertToFullSandboxPath(Cooker, *PCUncookedPath, true);
				const FString PCPath = PCCookedPath.Replace(TEXT("[Platform]"), *TargetPlatformName);


				FString Args(TEXT("build "));
				if (bBinaryStablePipelineCacheFilesFound)
				{
					Args += TEXT("\"");
					Args += StablePCBinary;
					Args += TEXT("\" ");
				}
				if (bTextualStablePipelineCacheFilesFound)
				{
					Args += TEXT("\"");
					Args += StablePCTextual;
					Args += TEXT("\" ");
				}

				int32 NumMatched = 0;
				for (int32 Index = 0; Index < SCLCSVPaths->Num(); Index++)
				{
					if (!(*SCLCSVPaths)[Index].Contains(ShaderFormat.ToString()))
					{
						continue;
					}
					NumMatched++;
					Args += TEXT(" ");
					Args += TEXT("\"");
					Args += (*SCLCSVPaths)[Index];
					Args += TEXT("\"");
				}
				if (!NumMatched)
				{
					UE_LOGF(LogCook, Warning, "Shader format %ls for platform %ls had stable pipeline cache files, but no stable keys files.", *ShaderFormat.ToString(), *TargetPlatformName);
					for (int32 Index = 0; Index < SCLCSVPaths->Num(); Index++)
					{
						UE_LOGF(LogCook, Warning, "    stable keys file: %ls", *((*SCLCSVPaths)[Index]));
					}
					continue;
				}

				Args += TEXT(" -chunkinfodir=\"");
				Args += FCookInternalsAccess::ConvertToFullSandboxPath(Cooker, FPaths::ProjectDir() / TEXT("Content"), true).Replace(TEXT("[Platform]"), *TargetPlatformName);
				Args += TEXT("\" ");
				Args += TEXT(" -library=");
				Args += LibraryName;
				Args += TEXT(" ");
				Args += TEXT(" -platform=");
				Args += TargetPlatformName;
				Args += TEXT(" ");
				Args += TEXT("\"");
				Args += PCPath;
				Args += TEXT("\"");
				UE_LOGF(LogCook, Display, "  With Args: %ls", *Args);

				int32 Result = GetShaderCookHost().RunShaderPipelineCacheTools(Args);

				if (Result)
				{
					LogCookerMessage(FString::Printf(TEXT("UShaderPipelineCacheToolsCommandlet failed %d"), Result), EMessageSeverity::Error);
				}
				else
				{
					UE_LOGF(LogCook, Display, "---- Done running UShaderPipelineCacheToolsCommandlet for platform %ls", *TargetPlatformName);

					// copy the resulting file to metadata for easier examination later
					if (IFileManager::Get().FileExists(*PCPath))
					{
						const FString RootPipelineCacheMetadataPath = FCookInternalsAccess::GetMetadataDirectory(Cooker) / TEXT("PipelineCaches");
						const FString PipelineCacheMetadataPathSB = FCookInternalsAccess::ConvertToFullSandboxPath(Cooker, *RootPipelineCacheMetadataPath, true);
						const FString PipelineCacheMetadataPath = PipelineCacheMetadataPathSB.Replace(TEXT("[Platform]"), *TargetPlatform->PlatformName());
						const FString PipelineCacheMetadataFileName = PipelineCacheMetadataPath / OutFilename;

						UE_LOGF(LogCook, Display, "Copying the binary PSO cache file %ls to %ls.", *PCPath, *PipelineCacheMetadataFileName);
						if (IFileManager::Get().Copy(*PipelineCacheMetadataFileName, *PCPath) != COPY_OK)
						{
							UE_LOGF(LogCook, Warning, "Failed to copy the binary PSO cache file %ls to %ls.", *PCPath, *PipelineCacheMetadataFileName);
						}
					}
				}
			}
		}
	}
}

void UE::Cook::FShaderCooker::SaveAndCloseGlobalShaderLibrary()
{
	const bool bCacheShaderLibraries = IsUsingShaderCodeLibrary();
	if (bCacheShaderLibraries)
	{
		const TCHAR* GlobalShaderLibName = TEXT("Global");

		// Save shader code map - cleaning directories is deliberately a separate loop here as we open the cache once per shader platform and we don't assume that they can't be shared across target platforms.
		for (const ITargetPlatform* TargetPlatform : FCookInternalsAccess::GetPlatformManager(Cooker).GetSessionPlatforms())
		{
			FinishPopulateShaderLibrary(TargetPlatform, GlobalShaderLibName, false /* bInitializeReferenceTracking */);
			SaveShaderLibrary(TargetPlatform, GlobalShaderLibName);
		}

		FShaderLibraryCooker::EndCookingLibrary(GlobalShaderLibName);
	}
}

void UE::Cook::FShaderCooker::GetShaderLibraryPaths(const ITargetPlatform* TargetPlatform,
	FString& OutShaderCodeDir, FString& OutMetaDataPath, bool bUseProjectDirForDLC)
{
	// TODO: Saving ShaderChunks into the DLC directory currently does not work, so we have the bUseProjectDirForDLC arg to save to Project
	const FString BasePath = (!Cooker.IsCookingDLC() || bUseProjectDirForDLC) ? FPaths::ProjectContentDir() : FCookInternalsAccess::GetContentDirectoryForDLC(Cooker);
	OutShaderCodeDir = FCookInternalsAccess::ConvertToFullSandboxPath(Cooker, *BasePath, true, TargetPlatform->PlatformName());

	const FString RootMetaDataPath = FCookInternalsAccess::GetMetadataDirectory(Cooker) / TEXT("PipelineCaches");
	OutMetaDataPath = FCookInternalsAccess::ConvertToFullSandboxPath(Cooker, *RootMetaDataPath, true, *TargetPlatform->PlatformName());
}

void UE::Cook::FShaderCooker::FinishPopulateShaderLibrary(const ITargetPlatform* TargetPlatform, const FString& Name, bool bInitializeReferenceTracking)
{
	FString ShaderCodeDir;
	FString MetaDataPath;
	GetShaderLibraryPaths(TargetPlatform, ShaderCodeDir, MetaDataPath);

	if (IsUsingZenShaderOutput())
	{
		// bInitializeReferenceTracking does not apply: the Zen state takes its references from how the cook references each package.
		if (!IsZenShaderTarget(TargetPlatform))
		{
			return; // Without shader formats the target has no library to populate.
		}
		FString Error;
		FZenShaderCookState* ZenShaderCookState = FShaderLibraryCookArtifact::GetZenShaderCookState(Cooker);
		FZenShaderCookState::FTarget* State = ZenShaderCookState ? &ZenShaderCookState->Targets.FindOrAdd(TargetPlatform) : nullptr;
		IShaderLibraryOplog* Oplog = State ? FindOrOpenShaderLibraryOplog(*State, Cooker, TargetPlatform, Error) : nullptr;
		bool bPopulated = false;
		if (State && Oplog && Name == TEXT("Global"))
		{
			// Global has no packages to describe it. Its state is the shader maps that this cook added to it; what it published
			// is read to tell whether the library is unchanged.
			TArray<FUnreadableShaderLibraryInput> Unreadable;
			if (ReadPublishedGlobalLibraryOps(*State, *Oplog, GetShaderFormatAndPlatformNames(TargetPlatform), Unreadable, Error))
			{
				LogUnreadableShaderLibraryInputs(TargetPlatform, Unreadable);
				TRACE_CPUPROFILER_EVENT_SCOPE(ZenShaders::PopulateGlobalLibrary);
				bPopulated = PopulateShaderLibraryFromAddedShaderMaps(TargetPlatform, Name, MetaDataPath, Error);
			}
			State->bGlobalPopulated = bPopulated;
		}
		else if (State && Oplog)
		{
			// Only what the package libraries published is read here. A cook that read it for its reuse decisions does
			// not read it again.
			bPopulated = true;
			if (State->PackageLibrariesPhase != EPackageLibrariesPhase::Primed)
			{
				TArray<FUnreadableShaderLibraryInput> Unreadable;
				bPopulated = ReadPublishedPackageLibraries(*State, *Oplog, Name, GetShaderFormatAndPlatformNames(TargetPlatform), Unreadable, Error);
				if (bPopulated)
				{
					LogUnreadableShaderLibraryInputs(TargetPlatform, Unreadable);
				}
			}
			State->PackageLibrariesPhase = bPopulated ? EPackageLibrariesPhase::Read : EPackageLibrariesPhase::NotRead;
		}
		if (!bPopulated)
		{
			if (State)
			{
				State->bPopulationFailed = true;
			}
			LogCookerMessage(FString::Printf(TEXT("Cannot populate Zen shader library %s: %s"), *Name, *Error),
				EMessageSeverity::Error);
		}
	}
	else
	{
		if (!FShaderLibraryCooker::FinishPopulateShaderLibrary(TargetPlatform, Name, ShaderCodeDir, MetaDataPath, bInitializeReferenceTracking))
		{
			LogCookerMessage(FString::Printf(TEXT("Failed to load the previously cooked shader library %s for platform %s. Shaders for packages that were not recooked in this incremental cook are missing from the cooked output."), *Name, *TargetPlatform->PlatformName()), EMessageSeverity::Error);
		}
	}
}

void UE::Cook::FShaderCooker::PruneShaderLibrary(const ITargetPlatform* TargetPlatform, const FString& Name)
{
	if (IsZenShaderTarget(TargetPlatform))
	{
		return; // The library state is built from the packages that the cook references: there is nothing to prune.
	}
	FShaderLibraryCooker::PruneShaderLibrary(TargetPlatform, Name);
}

bool UE::Cook::FShaderCooker::PrepareZenShaderLibraryState(const ITargetPlatform* TargetPlatform)
{
	if (!IsZenShaderTarget(TargetPlatform))
	{
		return true;
	}
	FZenShaderCookState* ZenShaderCookState = FShaderLibraryCookArtifact::GetZenShaderCookState(Cooker);
	FZenShaderCookState::FTarget* State = ZenShaderCookState ? ZenShaderCookState->Targets.Find(TargetPlatform) : nullptr;
	if (!State || State->bPopulationFailed)
	{
		return false; // Without a state the cook does not publish for the target; a failed population was reported.
	}
	if (State->PackageLibrariesPhase == EPackageLibrariesPhase::StateBuilt)
	{
		return true;
	}
	const FString LibraryName = GetProjectShaderLibraryName();
	if (State->PackageLibrariesPhase != EPackageLibrariesPhase::Read && State->PackageLibrariesPhase != EPackageLibrariesPhase::PackagesCollected)
	{
		LogCookerMessage(FString::Printf(TEXT("Cannot populate Zen shader library %s: what it published was not read"), *LibraryName), EMessageSeverity::Error);
		return false;
	}
	TRACE_CPUPROFILER_EVENT_SCOPE(ZenShaders::BuildLibraryStateFromDescriptions);
	const bool bPackagesCollected = State->PackageLibrariesPhase == EPackageLibrariesPhase::PackagesCollected;
	State->PackageLibrariesPhase = EPackageLibrariesPhase::StateBuilt;
	FString Error;
	auto Build = [&]()
	{
		if (!bPackagesCollected)
		{
			Error = TEXT("The cook has not reported its packages");
			return false;
		}
		// The members of the package libraries are decided from what the writer committed.
		TArray<FCommittedPackageRecord> CommittedRecords;
		FCookInternalsAccess::FindOrCreatePackageWriter(Cooker, TargetPlatform).GetEntries(
			[&CommittedRecords](TArrayView<const FPackageStoreEntryResource> /*Entries*/, TArrayView<const IPackageStoreWriter::FOplogCookInfo> CookInfos)
			{
				CommittedRecords = CollectCommittedPackageRecords(CookInfos);
			});
		const TArray<FName> Formats = GetShaderFormatAndPlatformNames(TargetPlatform);
		TArray<FShaderLibraryMember> AllMembers;
		for (FName Format : Formats)
		{
			TMap<FString, TArray<FShaderLibraryMember>>& MembersByLibrary = State->MembersByFormat.Add(Format);
			if (!SelectShaderLibraryMembers(*State, CommittedRecords, LibraryName, Format, SplitsShaderLibrariesByPlugin(Cooker), MembersByLibrary, Error))
			{
				return false;
			}
			for (const TPair<FString, TArray<FShaderLibraryMember>>& Pair : MembersByLibrary)
			{
				AllMembers.Append(Pair.Value);
			}
		}
		check(State->Oplog); // The read of what the libraries published opened it.
		if (!LoadMemberShaderDescriptions(*State, *State->Oplog, AllMembers, Error))
		{
			return false;
		}
		FString ShaderCodeDir;
		FString MetaDataPath;
		GetShaderLibraryPaths(TargetPlatform, ShaderCodeDir, MetaDataPath);
		for (FName Format : Formats)
		{
			TArray<FShaderLibraryDescribedPackage> Packages;
			for (const TPair<FString, TArray<FShaderLibraryMember>>& Pair : State->MembersByFormat.FindChecked(Format))
			{
				for (const FShaderLibraryMember& Member : Pair.Value)
				{
					const FShaderLibraryCaptureOutput& Description = State->CommittedDescriptions.FindChecked(Member.PackageName);
					for (const FShaderLibraryCapturedMap& Map : Description.Maps)
					{
						if (Map.FormatName == Format && Map.LibraryName != LibraryName)
						{
							Error = FString::Printf(TEXT("Package %s describes a shader map of library %s"), *Member.PackageName.ToString(), *Map.LibraryName);
							return false;
						}
					}
					Packages.Add({ &Description, Member.Type });
				}
			}
			uint32 PublishedResourceHeaderSize = 0;
			TArray<FShaderLibraryStageMetadata> PublishedStages;
			const FShaderLibraryIndex* PublishedIndex = State->PublishedIndexes.Find(Format);
			if (PublishedIndex && PublishedIndex->BaseLibraryName == LibraryName)
			{
				PublishedResourceHeaderSize = PublishedIndex->ResourceHeaderSize;
				for (const FShaderLibraryIndexStage& Listed : PublishedIndex->Stages)
				{
					FShaderLibraryStageMetadata& Stage = PublishedStages.AddDefaulted_GetRef();
					Stage.Name = Listed.Name;
					Stage.FormatName = Format;
					Stage.ChunkId = Listed.ChunkId;
				}
			}
			else if (PublishedIndex)
			{
				// The libraries of another base name are no cook's input under this name, and this cook's publication retires
				// them. Their Stages are not in the state, so nothing after this names their sidecars.
				for (const FShaderLibraryIndexStage& Listed : PublishedIndex->Stages)
				{
					if (!TryDeleteShaderLibraryStageSidecars(PublishedIndex->BaseLibraryName, Listed.ChunkId, Format, ShaderCodeDir, MetaDataPath))
					{
						Error = FString::Printf(TEXT("Cannot delete the sidecars of Stage %s"), *Listed.Name);
						return false;
					}
				}
			}
			if (!PopulateShaderLibraryFromDescriptions(TargetPlatform, LibraryName, Format, MetaDataPath, PublishedResourceHeaderSize,
				Packages, MoveTemp(PublishedStages), Error))
			{
				return false;
			}
		}
		return true;
	};
	if (!Build())
	{
		State->bPopulationFailed = true;
		LogCookerMessage(FString::Printf(TEXT("Cannot populate Zen shader library %s: %s"), *LibraryName, *Error), EMessageSeverity::Error);
		return false;
	}
	return true;
}

void UE::Cook::FShaderCooker::SaveShaderLibrary(const ITargetPlatform* TargetPlatform, const FString& Name)
{
	FString ShaderCodeDir;
	FString MetaDataPath;
	GetShaderLibraryPaths(TargetPlatform, ShaderCodeDir, MetaDataPath);

	if (IsUsingZenShaderOutput())
	{
		if (!IsZenShaderTarget(TargetPlatform))
		{
			return; // Without shader formats the target has no library to publish.
		}
		TRACE_CPUPROFILER_EVENT_SCOPE(ZenShaders::SaveLibrary);
		TRACE_CPUPROFILER_EVENT_SCOPE_TEXT(*Name);
		const bool bGlobal = Name == TEXT("Global");
		FZenShaderCookState* ZenShaderCookState = FShaderLibraryCookArtifact::GetZenShaderCookState(Cooker);
		FZenShaderCookState::FTarget* State = ZenShaderCookState
			? ZenShaderCookState->Targets.Find(TargetPlatform) : nullptr;
		const bool bPopulated = bGlobal ? State && !State->bPopulationFailed && State->bGlobalPopulated
			: PrepareZenShaderLibraryState(TargetPlatform);
		if (!bPopulated)
		{
			LogCookerMessage(TEXT("Zen shader publication has no successfully populated library"),
				EMessageSeverity::Error);
			return;
		}
		check(State->Oplog); // The read that populated the library opened it.
		IShaderLibraryOplog& Oplog = *State->Oplog;
		TArray<FString>& PlatformSCLCSVPaths = OutSCLCSVPaths.FindOrAdd(FName(TargetPlatform->PlatformName()));
		FString ErrorString;
		TArray<FShaderLibraryPublicationSource> Sources;
		const EPackagingSystem PackagingSystem = Cooker.IsUsingIoStore()
			? EPackagingSystem::IoStore : EPackagingSystem::Loose;
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(ZenShaders::PrepareLibrarySources);
			if (!PrepareShaderLibraryPublicationSources(TargetPlatform, Name,
				ShaderCodeDir, MetaDataPath, PackagingSystem, PlatformSCLCSVPaths, Sources, ErrorString))
			{
				LogCookerMessage(ErrorString, EMessageSeverity::Error);
				return;
			}
		}
		TArray<FName> Formats;
		TargetPlatform->GetAllTargetedShaderFormats(Formats);
		if (Sources.Num() != Formats.Num())
		{
			LogCookerMessage(TEXT("Missing effective shader publication metadata for a targeted format"), EMessageSeverity::Error);
			return;
		}
		const FString CookRoot = FPaths::ConvertRelativePathToFull(
			FCookInternalsAccess::GetSandboxDirectory(Cooker, TargetPlatform->PlatformName()));
		// A path of the sandbox relative to the cooked platform directory, with forward slashes and no trailing slash.
		auto TryMakeCookRootRelativePath = [&CookRoot](const FString& SandboxPath, FString& OutPath)
		{
			OutPath = FPaths::ConvertRelativePathToFull(SandboxPath);
			const bool bInCookRoot = FPaths::MakePathRelativeTo(OutPath, *CookRoot) && !OutPath.StartsWith(TEXT(".."));
			OutPath.ReplaceInline(TEXT("\\"), TEXT("/"));
			OutPath.RemoveFromEnd(TEXT("/"));
			return bInCookRoot && !OutPath.IsEmpty();
		};
		FString ProjectChunkDirectory;
		if (!TryMakeCookRootRelativePath(ShaderCodeDir, ProjectChunkDirectory))
		{
			LogCookerMessage(FString::Printf(TEXT("Invalid cooked shader directory for %ls"), *Name), EMessageSeverity::Error);
			return;
		}
		for (const FShaderLibraryPublicationSource& Source : Sources)
		{
			TRACE_CPUPROFILER_EVENT_SCOPE_TEXT(*Source.FormatName.ToString());
			// Stage names are selectors. Derive their pak-relative destinations from the
			// actual cooked content directories, including the DLC Plugins subpath.
			FString ChunkCodeDir, ChunkMetaDataPath;
			GetShaderLibraryPaths(TargetPlatform, ChunkCodeDir, ChunkMetaDataPath,
				true /* bUseProjectDirForDLC */);
			bool bValidDestinations = true;
			TArray<FString> Destinations;
			Destinations.Reserve(Source.StageViews.Num());
			for (const FShaderLibraryStageMetadata& Stage : Source.StageViews)
			{
				FString RelativePath;
				if (Stage.Name.IsEmpty() || FPaths::GetCleanFilename(Stage.Name) != Stage.Name ||
					!TryMakeCookRootRelativePath((Stage.ChunkId == INDEX_NONE ? ShaderCodeDir : ChunkCodeDir) / Stage.Name, RelativePath))
				{
					bValidDestinations = false;
					break;
				}
				Destinations.Add(TEXT("../../../") + RelativePath);
			}
			if (!bValidDestinations)
			{
				LogCookerMessage(FString::Printf(TEXT("Invalid cooked shader Stage destination for %ls/%ls"),
					*Name, *Source.FormatName.ToString()), EMessageSeverity::Error);
				continue;
			}
			// Global is one library op; the project's shaders are package libraries, and their index op holds the inputs.
			if (!bGlobal)
			{
				const TMap<FString, TArray<FShaderLibraryMember>>& MembersByLibrary = State->MembersByFormat.FindChecked(Source.FormatName);
				TMap<FString, FString> ChunkDirectories;
				FString DirectoryError;
				for (const TPair<FString, TArray<FShaderLibraryMember>>& Pair : MembersByLibrary)
				{
					const FString PluginName = GetPackageShaderLibraryPlugin(Source.LibraryName, Pair.Key);
					FString Directory = ProjectChunkDirectory;
					if (!PluginName.IsEmpty())
					{
						const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindEnabledPlugin(PluginName);
						if (!Plugin)
						{
							DirectoryError = FString::Printf(TEXT("Shader library %ls is of plugin %ls, which is not enabled"), *Pair.Key, *PluginName);
							break;
						}
						if (!TryMakeCookRootRelativePath(FCookInternalsAccess::ConvertToFullSandboxPath(Cooker, *Plugin->GetContentDir(),
								true, TargetPlatform->PlatformName()), Directory))
						{
							DirectoryError = FString::Printf(TEXT("The content of plugin %ls of shader library %ls is not cooked into the cook directory"),
								*PluginName, *Pair.Key);
							break;
						}
					}
					ChunkDirectories.Add(Pair.Key, MoveTemp(Directory));
				}
				if (!DirectoryError.IsEmpty())
				{
					LogCookerMessage(DirectoryError, EMessageSeverity::Error);
					continue;
				}
				const FPackageLibraryPlan Plan = PlanPackageShaderLibraries(*State, Source, Destinations, ProjectChunkDirectory, ChunkDirectories, MembersByLibrary);
				TMap<FIoHash, FCompositeBuffer> StoredResources;
				if (Plan.NeedsStoredResources() && !GetShaderLibraryStoredResources(Name, Source.FormatName, StoredResources))
				{
					LogCookerMessage(FString::Printf(TEXT("No stored shaders for %s/%s"), *Name, *Source.FormatName.ToString()), EMessageSeverity::Error);
					continue;
				}
				if (!PublishPackageShaderLibraries(*State, Oplog, Source, Destinations, ProjectChunkDirectory, ChunkDirectories, MembersByLibrary, Plan, StoredResources, ErrorString))
				{
					LogCookerMessage(FString::Printf(TEXT("Cannot publish shader libraries of %ls: %ls"), *Name, *ErrorString), EMessageSeverity::Error);
					continue;
				}
				UE_LOGF(LogCook, Display, "Package libraries of %ls %ls: %d, built %d", *Name, *Source.FormatName.ToString(), Plan.Live.Num(), Plan.Dirty.Num());
				continue;
			}
			const FString Key = MakeZenShaderLibraryOpKey(Name, Source.FormatName);
			TArray<FShaderHash> RuntimeMaps;
			RuntimeMaps.Append(Source.CurrentGlobalMaps);
			const FIoHash InputHash = HashShaderPublicationInputs(HashShaderLibraryPublicationMetadata(Source), RuntimeMaps, Destinations, ProjectChunkDirectory);
			const FCbObject* PublishedOp = State->PublishedOps.Find(Key);
			if (IsShaderLibraryOpBuiltFrom(PublishedOp, InputHash))
			{
				TRACE_COUNTER_INCREMENT(ZenShaderPublicationInputHits);
				continue;
			}
			TRACE_COUNTER_INCREMENT(ZenShaderPublicationInputMisses);
			FShaderLibraryPreparedOutput Prepared;
			if (!PrepareShaderLibraryPublication(TargetPlatform, Name, Source.FormatName, Prepared, ErrorString))
			{
				LogCookerMessage(ErrorString, EMessageSeverity::Error);
				continue;
			}
			for (int32 Index = 0; Index < Prepared.StageViews.Num(); ++Index)
			{
				Prepared.StageViews[Index].Destination = MoveTemp(Destinations[Index]);
			}
			FZenShaderLibraryOutput Output = MovePreparedToZen(MoveTemp(Prepared));
			Output.InputHash = InputHash;
			Output.ChunkDirectory = ProjectChunkDirectory;
			Output.RequiredRuntimeMaps = MoveTemp(RuntimeMaps);
			const bool bRetire = Output.RequiredRuntimeMaps.IsEmpty() &&
				Output.Reusable.Metadata.GetNumShaderMaps() == 0 &&
				Output.Reusable.Metadata.GetNumShaders() == 0 && Output.StageViews.IsEmpty();
			if (bRetire)
			{
				if (PublishedOp && !RetireShaderLibraryOp(*State, Oplog, Key, ErrorString))
				{
					LogCookerMessage(ErrorString, EMessageSeverity::Error);
				}
				continue;
			}
			FCbPackage Operation;
			bool bUnchanged = false;
			if (!BuildZenShaderLibraryOp(Output, PublishedOp, Operation, bUnchanged, ErrorString))
			{
				TRACE_COUNTER_INCREMENT(ZenShaderBuildFailed);
				LogCookerMessage(FString::Printf(TEXT("Cannot build shader library %ls: %ls"),
					*Key, *ErrorString), EMessageSeverity::Error);
				continue;
			}
			if (!bUnchanged && !AppendShaderLibraryOp(*State, Oplog, Key, MoveTemp(Operation), ErrorString))
			{
				LogCookerMessage(ErrorString, EMessageSeverity::Error);
			}
		}
		for (const FString& Item : PlatformSCLCSVPaths)
		{
			UE_LOGF(LogCook, Display, "Saved scl.csv %ls for platform %ls, %lld bytes", *Item,
				*TargetPlatform->PlatformName(), IFileManager::Get().FileSize(*Item));
		}
		return;
	}

	TArray<FString>& PlatformSCLCSVPaths = OutSCLCSVPaths.FindOrAdd(FName(TargetPlatform->PlatformName()));
	FString ErrorString;
	bool bHasData;
	EPackagingSystem PackagingSystem = Cooker.IsUsingIoStore() ? EPackagingSystem::IoStore
		: EPackagingSystem::Loose;
	if (!FShaderLibraryCooker::SaveShaderLibraryWithoutChunking(TargetPlatform, Name, ShaderCodeDir, MetaDataPath,
		PlatformSCLCSVPaths, PackagingSystem, ErrorString, bHasData))
	{
		// This is fatal - In this case we should cancel any launch on device operation or package write but we don't want to assert and crash the editor
		LogCookerMessage(FString::Printf(TEXT("%s"), *ErrorString), EMessageSeverity::Error);
	}
	else if (bHasData)
	{
		for (const FString& Item : PlatformSCLCSVPaths)
		{
			UE_LOGF(LogCook, Display, "Saved scl.csv %ls for platform %ls, %lld bytes", *Item, *TargetPlatform->PlatformName(),
				IFileManager::Get().FileSize(*Item));
		}
	}
}

void UE::Cook::FShaderCooker::ShutdownShaderLibraryCooker(const FString& ProjectShaderLibraryName)
{
	FShaderLibraryCooker::EndCookingLibrary(ProjectShaderLibraryName);
	FShaderLibraryCooker::Shutdown();
	if (ShaderLibraryArtifact)
	{
		ShaderLibraryArtifact->ResetZenShaderCookState(false /* bZenShaderOutput */);
	}
}

void UE::Cook::FShaderCooker::ShutdownShaderLibraryCookerAndCompilers(const FString& ProjectShaderLibraryName)
{
	ShutdownShaderLibraryCooker(ProjectShaderLibraryName);

	TConstArrayView<const ITargetPlatform*> SessionPlatforms = FCookInternalsAccess::GetPlatformManager(Cooker).GetSessionPlatforms();
	const FString MetadataDirectory = FCookInternalsAccess::GetMetadataDirectory(Cooker);
	TArray<FString> PlatformMetadataDirs;
	PlatformMetadataDirs.Reserve(SessionPlatforms.Num());
	for (const ITargetPlatform* TargetPlatform : SessionPlatforms)
	{
		PlatformMetadataDirs.Add(FCookInternalsAccess::ConvertToFullSandboxPath(Cooker, MetadataDirectory, true, TargetPlatform->PlatformName()));
	}
	GetShaderCookHost().ShutdownShaderCompilers(SessionPlatforms, PlatformMetadataDirs);
}

void UE::Cook::FShaderCooker::DumpShaderTypeStats(const ITargetPlatform* TargetPlatform, const FString& PlatformNameString)
{
	using namespace UE::Cook;

	auto GetCookStatus = [this, TargetPlatform]
	(FName AssetName, bool& bOutImplemented, bool& bOutReferenced, bool& bOutRecooked)
		{
			bOutImplemented = true;
			bOutReferenced = false;
			bOutRecooked = false;

			FPackageData* PackageData = FCookInternalsAccess::GetPackageDatas(Cooker).FindPackageDataByPackageName(AssetName);
			if (!PackageData)
			{
				return;
			}
			FPackagePlatformData& PlatformData = PackageData->FindOrAddPlatformData(TargetPlatform);
			bOutReferenced = PlatformData.IsCookSucceeded();
			bOutRecooked = !PlatformData.IsIncrementallySkipped();
		};
	FShaderLibraryCooker::DumpShaderTypeStats(
		GShaderCompileJobManager->GetAbsoluteShaderDebugInfoDirectory(),
		FCookInternalsAccess::ConvertToFullSandboxPath(Cooker, FCookInternalsAccess::GetMetadataDirectory(Cooker), true, PlatformNameString),
		GetCookStatus);
}

bool UE::Cook::FShaderCooker::RecompileChangedShaders(const TArray<const ITargetPlatform*>& TargetPlatforms)
{
	bool bShadersRecompiled = false;
	for (const ITargetPlatform* TargetPlatform : TargetPlatforms)
	{
		bShadersRecompiled |= GetShaderCookHost().RecompileChangedShaders(TargetPlatform->PlatformName());
	}
	return bShadersRecompiled;
}

namespace UE::Cook
{

static FAutoCookArtifact GShaderCookerArtifact(
	[](FCookDirector& Cooker) -> TRefCountPtr<ICookArtifact> { return new FShaderCooker(Cooker); });

void FShaderCooker::OnSessionPlatformsSelected(FBeginCookContext& BeginContext)
{
	ResolveShaderLibraryOutputMode(BeginContext);
	// Registered here so that the cook compares its settings with the previous cook's when it loads them.
	if (!Cooker.IsCookWorkerMode() || Cooker.IsCoordinatorCookByTheBook())
	{
		RegisterShaderLibraryIncrementalCookArtifact(BeginContext);
	}
}

void FShaderCooker::OnBeginCookSettingsLoaded(FBeginCookContext& BeginContext)
{
	if (!Cooker.IsCookWorkerMode())
	{
		GetShaderCookHost().SkipShaderCompilation(IsMaterialShaderCompilationDisabled());
		return;
	}
	if (Cooker.IsCoordinatorCookOnTheFly())
	{
		GetShaderCookHost().SkipShaderCompilation(bDisableShaderCompilationDuringCookOnTheFly);
		GetShaderCookHost().SetAllowForIncompleteShaderMaps(bAllowIncompleteShaderMapsDuringCookOnTheFly);
	}
	if (IsMaterialShaderCompilationDisabled())
	{
		GetShaderCookHost().SkipShaderCompilation(true);
	}
}

void FShaderCooker::OnBeginCookStartAsyncWork(FBeginCookContext& BeginContext)
{
	if (!Cooker.IsCookWorkerMode() || Cooker.IsCoordinatorCookByTheBook())
	{
		// start shader code library cooking asynchronously; we block on it later
		BeginCookStartShaderCodeLibrary(BeginContext);
	}
}

void FShaderCooker::OnBeginCookSandboxReady(FBeginCookContext& BeginContext)
{
	if (!Cooker.IsCookWorkerMode() || Cooker.IsCoordinatorCookByTheBook())
	{
		BeginCookFinishShaderCodeLibrary(BeginContext);
	}
}

void FShaderCooker::OnBeginCookPackageWritersReady(FBeginCookContext& BeginContext)
{
	PrimeZenShaderIncrementalState(BeginContext);
}

// SkipSaveAssetRegistry also skips the shader libraries, which need the asset registry and the cooker open order.
bool FShaderCooker::SavesShaderLibraries() const
{
	return IsUsingShaderCodeLibrary() && !FParse::Param(FCommandLine::Get(), TEXT("SkipSaveAssetRegistry"));
}

void FShaderCooker::OnEndCookRegisterChunkDataGenerators()
{
	if (SavesShaderLibraries())
	{
		RegisterShaderChunkDataGenerator();
	}
}

// Loads the previous version of the shader libraries for all platforms. The cook then reports which assets each
// platform still references, and OnEndCookAfterCollect removes the shaders that are no longer referenced. All
// platforms report before any is pruned because platforms can share shader formats.
void FShaderCooker::OnEndCookBeforeCollect()
{
	if (SavesShaderLibraries())
	{
		const FString LibraryName = GetProjectShaderLibraryName();
		const bool bInitializeReferenceTracking = FCookInternalsAccess::IsDependencyTrackingEnabled(Cooker);
		for (const ITargetPlatform* TargetPlatform : FCookInternalsAccess::GetPlatformManager(Cooker).GetSessionPlatforms())
		{
			UE_SCOPED_HIERARCHICAL_COOKTIMER(FinishPopulateShaderLibrary);
			FinishPopulateShaderLibrary(TargetPlatform, LibraryName, bInitializeReferenceTracking);
		}
	}
}

void FShaderCooker::OnEndCookAfterCollect()
{
	if (FCookInternalsAccess::IsDependencyTrackingEnabled(Cooker) && SavesShaderLibraries())
	{
		UE_SCOPED_HIERARCHICAL_COOKTIMER(PruneShaderLibrary);

		const FString LibraryName = GetProjectShaderLibraryName();
		for (const ITargetPlatform* TargetPlatform : FCookInternalsAccess::GetPlatformManager(Cooker).GetSessionPlatforms())
		{
			if (!FCookInternalsAccess::FindOrCreateSaveContext(Cooker, TargetPlatform).PackageWriterCapabilities.bReadOnly)
			{
				PruneShaderLibrary(TargetPlatform, LibraryName);
			}
		}
	}
}

// With the asset registry and cooker open order written there is enough information to split the shader library
// into parts for each chunk and (possibly) lay out the code in accordance with the file order.
void FShaderCooker::OnEndCookSavePlatform(const ITargetPlatform* TargetPlatform)
{
	if (SavesShaderLibraries())
	{
		const FString LibraryName = GetProjectShaderLibraryName();
		SaveShaderLibrary(TargetPlatform, LibraryName);
		CreatePipelineCache(TargetPlatform, LibraryName);
		DumpShaderTypeStats(TargetPlatform, TargetPlatform->PlatformName());
	}
}

void FShaderCooker::OnEndCookShutdown()
{
	UE_LOGF(LogCookStatus, Display, "Shutting down shader library cooker & shader compilers");
	const FString LibraryName = GetProjectShaderLibraryName();
	check(!LibraryName.IsEmpty());
	ShutdownShaderLibraryCookerAndCompilers(LibraryName);
}

void FShaderCooker::OnShutdownCookByTheBook()
{
	// A cancelled cook doesn't get OnEndCookShutdown. The collection reads through the artifact reader of this cook, so it must not
	// outlive the cook.
	if (FShaderLibraryCooker::IsShaderLibraryEnabled())
	{
		ShutdownShaderLibraryCooker(GetProjectShaderLibraryName());
	}
	if (IsMaterialShaderCompilationDisabled())
	{
		GetShaderCookHost().SkipShaderCompilation(false);
	}
}

void FShaderCooker::OnFinishCookWorker()
{
	ShutdownShaderLibraryCookerAndCompilers(GetProjectShaderLibraryName());
}

void FShaderCooker::OnShutdownCookWorker()
{
	if (Cooker.IsCoordinatorCookOnTheFly())
	{
		OnShutdownCookOnTheFly();
	}
	OnShutdownCookByTheBook();
}

void FShaderCooker::AddPollables()
{
	using FPollable = FCookInternalsAccess::FPollable;
	FCookInternalsAccess::AddPollable(Cooker, new FPollable(TEXT("ShaderCompilingManager"), 60.f, 5.f, [this](FTickStackData& StackData)
	{
		TickShaderCompilingManager(Cooker, StackData);
	}));
	if (Cooker.IsCookOnTheFlyMode())
	{
		RecompileRequestsPollable = new FPollable(TEXT("RecompileShaderRequests"), FPollable::EManualTrigger(),
			[this](FTickStackData& StackData) { TickRecompileShaderRequestsPrivate(StackData); });
		FCookInternalsAccess::AddPollable(Cooker, RecompileRequestsPollable);
	}
	// Releases the RHI resources of shaders and shader maps, and deletes pending cleanup objects.
	FCookInternalsAccess::AddPollable(Cooker, new FPollable(TEXT("FlushRenderingCommands"), 60.f, 5.f, [](FTickStackData&)
	{
		UE_SCOPED_COOKTIMER_AND_DURATION(CookByTheBook_TickCommandletStats, DetailedCookStats::TickLoopFlushRenderingCommandsTimeSec);
		FlushRenderingCommands();
	}));
}

void FShaderCooker::OnStartCookOnTheFly()
{
	GetShaderCookHost().SkipShaderCompilation(bDisableShaderCompilationDuringCookOnTheFly);
	GetShaderCookHost().SetAllowForIncompleteShaderMaps(bAllowIncompleteShaderMapsDuringCookOnTheFly);
}

#if WITH_COTF
static bool RecompileShaders(FShaderCooker& ShaderCooker, ICookOnTheFlyClientConnection& Connection, const FCookOnTheFlyRequest& Request)
{
	FCookDirector& Cooker = ShaderCooker.Cooker;
	FCookOnTheFlyResponse Response(Request);

	if (!Connection.GetTargetPlatform())
	{
		UE_LOGF(LogCook, Warning, "RecompileShadersRequest from editor client");
		Response.SetStatus(ECookOnTheFlyMessageStatus::Error);
	}
	else
	{
		const FString PlatformName = Connection.GetTargetPlatform()->PlatformName();
		const TUniquePtr<IShaderRecompileRequest> RecompileRequest = GetShaderCookHost().ReadShaderRecompileRequest(PlatformName, *Request.ReadBody());

		FEventRef RecompileCompletedEvent;
		bool bRequestCancelled = false;
		FRecompileShaderCompletedCallback RecompileCompleted = [&RecompileCompletedEvent, &bRequestCancelled](bool bCancelled)
		{
			bRequestCancelled = bCancelled;
			RecompileCompletedEvent->Trigger();
		};

		// The callback captures this thread's stack, so the request must either be queued and waited on, or never queued at all.
		bool bRequestQueued = false;
		{
			FScopeLock AcceptLock(&ShaderCooker.RecompileRequestsAcceptLock);
			if (RecompileRequest && ShaderCooker.bAcceptingRecompileRequests)
			{
				FCookInternalsAccess::GetPackageTracker(Cooker).RecompileRequests.Enqueue({ RecompileRequest.Get(), PlatformName, MoveTemp(RecompileCompleted) });
				bRequestQueued = true;
			}
		}

		if (bRequestQueued)
		{
			ShaderCooker.RecompileRequestsPollable->Trigger(Cooker);
			RecompileCompletedEvent->Wait();
		}
		else
		{
			bRequestCancelled = true;
		}

		if (bRequestCancelled)
		{
			UE_LOGF(LogCook, Display, "RecompileShaders request cancelled because the cook on the fly server is shutting down or clearing its cooked data");
			Response.SetStatus(ECookOnTheFlyMessageStatus::Error);
		}
		else
		{
			RecompileRequest->WriteResult(*Response.WriteBody());
		}
	}
	return Connection.SendMessage(Response);
}
#endif

void FShaderCooker::OnCookOnTheFlyNetworkServerCreated()
{
#if WITH_COTF
	FCookInternalsAccess::GetCookOnTheFlyNetworkServer(Cooker).OnRequest(ECookOnTheFlyMessage::RecompileShaders).BindLambda(
		[this](ICookOnTheFlyClientConnection& Connection, const FCookOnTheFlyRequest& Request)
		{
			return RecompileShaders(*this, Connection, Request);
		});
#endif
}

void FShaderCooker::OnBeginCookOnTheFly(FBeginCookContext& BeginContext)
{
	UE_LOGF(LogCook, Display, "Initializing shaders for cook-on-the-fly");
	SaveGlobalShaderMapFiles(BeginContext.TargetPlatforms, /*bChangedOnly*/ false);
}

void FShaderCooker::OnStopCookOnTheFlyRequests()
{
	CancelPendingRecompileRequests(/*bInStopAcceptingNewRequests*/ true);
}

void FShaderCooker::OnShutdownCookOnTheFly()
{
	if (bDisableShaderCompilationDuringCookOnTheFly)
	{
		GetShaderCookHost().SkipShaderCompilation(false);
	}
	if (bAllowIncompleteShaderMapsDuringCookOnTheFly)
	{
		GetShaderCookHost().SetAllowForIncompleteShaderMaps(false);
	}
}

// The cvars of a shader platform are those of the platform it is cooked for.
void FShaderCooker::RegisterPlatformCVarMappings(const ITargetPlatform* TargetPlatform)
{
	if (TargetPlatform == GetTargetPlatformManager()->GetRunningTargetPlatform())
	{
		return;
	}
	const FName PlatformName(*TargetPlatform->IniPlatformName());
	TArray<FName> ShaderFormats;
	TargetPlatform->GetAllTargetedShaderFormats(ShaderFormats);
	for (FName ShaderFormat : ShaderFormats)
	{
		ConsoleVariablePlatformMapping::RegisterShaderPlatformToPlatformMapping((int)ShaderFormatNameToShaderPlatform(ShaderFormat), PlatformName);
	}
}

// Stats are aggregated on the coordinator, so only the coordinator, or a single process cook, writes them.
void FShaderCooker::PrintDetailedCookStats()
{
	if (!Cooker.IsCookWorkerMode())
	{
		GetShaderCookHost().WriteShaderStats();
	}
}

void FShaderCooker::BeginPackageSave(FCookPackageSave& Save)
{
	// Both output modes record producers so an interrupted cook can later switch
	// modes without invalidating unrelated packages. Only Zen output stores descriptions.
	if (!IsUsingShaderCodeLibrary() || !Save.PackageWriter.GetCookCapabilities().bShaderMapDependencies)
	{
		return;
	}
	TArray<FName> ShaderFormats;
	Save.TargetPlatform->GetAllTargetedShaderFormats(ShaderFormats);
	Save.ShaderMapHashes.Emplace();
	BeginShaderLibraryCapture(Save.ArchiveCookContext, Save.PackageName, Save.TargetPlatform, ShaderFormats);
}

void FShaderCooker::EndPackageSave(FCookPackageSave& Save)
{
	if (!Save.ShaderMapHashes.IsSet())
	{
		return;
	}
	FShaderLibraryCaptureOutput Capture;
	if (TakeShaderLibraryCapture(Save.ArchiveCookContext, Capture))
	{
		check(Capture.PackageName == Save.PackageName);
		Save.ShaderMapHashes = GetShaderLibraryDescriptionMapHashes(Capture);
		if (IsZenShaderTarget(Save.TargetPlatform))
		{
			RemoveShaderLibraryDescription(Save.Attachments);
			// A package without shader maps commits no description.
			if (!Capture.Maps.IsEmpty())
			{
				Save.Attachments.Add({ FName(ShaderLibraryDescriptionAttachmentKey),
					SerializeShaderLibraryDescription(MoveTemp(Capture)), Artifact::Attachment });
			}
		}
	}
	else if (IsZenShaderTarget(Save.TargetPlatform))
	{
		// The save has no capture to commit. Set hashes are what tells ValidatePackageSave and
		// CommitPackageSave that a capture was taken: one without shader maps leaves no description.
		Save.ShaderMapHashes.Reset();
	}
}

bool FShaderCooker::ValidatePackageSave(const FCookPackageSave& Save)
{
	if (!IsZenShaderTarget(Save.TargetPlatform) || Save.ShaderMapHashes.IsSet())
	{
		return true;
	}
	UE_LOGF(LogCook, Error, "Successful save of %ls had no authoritative Zen shader capture",
		*Save.PackageName.ToString());
	return false;
}

void FShaderCooker::CommitPackageSave(FCookPackageSave& Save, bool bSuccessful)
{
	const bool bRecorded = Save.ShaderMapHashes.IsSet() && Save.PackageWriter.SetPackageShaderMapHashes(Save.PackageName,
		bSuccessful ? MoveTemp(Save.ShaderMapHashes.GetValue()) : TArray<FShaderHash>());
	if (!IsZenShaderTarget(Save.TargetPlatform))
	{
		return;
	}
	FZenShaderCookState::FTarget& ShaderState =
		FShaderLibraryCookArtifact::GetZenShaderCookState(Save.Cooker)->Targets.FindOrAdd(Save.TargetPlatform);
	FIoHash Expected;
	if (!bSuccessful)
	{
		RemoveShaderLibraryDescription(Save.Attachments);
	}
	else if (bRecorded)
	{
		const FCbObject* Description = FindShaderLibraryDescription(Save.Attachments);
		Expected = Description ? Description->GetHash() : GetNoShaderLibraryDescriptionHash();
	}
	RecordShaderLibrarySaveResult(ShaderState, Save.PackageName, Expected,
		bSuccessful && Save.ShaderMapHashes.IsSet() && !bRecorded);
}

void FShaderCooker::GetIncrementalAttachmentKeys(TArray<FUtf8StringView>& OutKeys) const
{
	if (IsUsingZenShaderOutput())
	{
		OutKeys.Add(ShaderLibraryDescriptionAttachmentKey);
	}
}

bool FShaderCooker::CanReuseCommittedPackage(const ITargetPlatform* TargetPlatform, FName PackageName,
	const FIncrementalCookAttachments& Attachments) const
{
	if (IsZenShaderDescriptionReusable(TargetPlatform, PackageName, Attachments))
	{
		return true;
	}
	UE_LOGF(LogCook, Display,
		"Recooking %ls for %ls because its committed shader description is missing or unconsumed",
		*PackageName.ToString(), *TargetPlatform->PlatformName());
	return false;
}

} // namespace UE::Cook

#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"
#include "UObject/ArchiveCookContext.h"

static bool TestShaderCookDescription(FAutomationTestBase& Test)
{
	auto Descriptor = [](uint64 ShaderHash, uint8 Byte)
	{
		FShaderLibraryResourceDescriptor Result;
		Result.ShaderHash.Hash = ShaderHash;
		uint8 Bytes[16];
		FMemory::Memset(Bytes, Byte, sizeof(Bytes));
		Result.RawHash = FIoHash::HashBuffer(Bytes, sizeof(Bytes));
		Result.UncompressedSize = 4;
		Result.CompressedSize = 4;
		Result.Frequency = SF_Vertex;
		return Result;
	};
	auto Map = [](const FString& LibraryName, uint64 MapHash,
		TArray<FShaderLibraryResourceDescriptor> Shaders)
	{
		FShaderLibraryCapturedMap Result;
		Result.LibraryName = LibraryName;
		Result.FormatName = FName(TEXT("PCD3D_SM6-PCD3D_SM6"));
		Result.ResourceHash.Hash = MapHash;
		Result.Shaders = MoveTemp(Shaders);
		Result.Uses.SetNum(Result.Shaders.Num());
		return Result;
	};
	FShaderLibraryCaptureOutput Captured;
	Captured.PackageName = FName(TEXT("/Game/ZenCookDescriptionFixture"));
	Captured.Maps.Add(Map(TEXT("Lyra"), 200, {Descriptor(30, 0x31), Descriptor(10, 0x11)}));
	Captured.Maps.Add(Map(TEXT("Global"), 100, {Descriptor(20, 0x21)}));
	Captured.Maps[0].Uses.SetNum(2);
	Captured.Maps[0].Uses[0].Types = {5};
	Captured.Maps[0].Uses[1].Types = {7};
	Captured.Maps[0].Uses[1].PipelineUsage = EShaderPipelineUsageFlags::SupportsNullPixelShader;
	Captured.Maps[0].Uses[1].PlatformHash.Size = 2;
	Captured.Maps[0].Uses[1].PlatformHash.Bytes[0] = 0xAB;
	FShaderLibraryCapturedMap DuplicateContribution = Captured.Maps[0];
	DuplicateContribution.Uses[0].Types = {3};
	DuplicateContribution.Uses[0].PipelineUsage = EShaderPipelineUsageFlags::SupportsNullPixelShader;
	DuplicateContribution.Uses[0].PlatformHash.Size = 1; // Known where the other contribution does not know it.
	DuplicateContribution.Uses[0].PlatformHash.Bytes[0] = 0x05;
	DuplicateContribution.Uses[1].PlatformHash.Bytes[0] = 0x01; // Smaller than the other contribution's.
	Captured.Maps.Add(DuplicateContribution); // A repeated contribution is one published row with the union of its uses.
	const FCbObject Encoded = UE::Cook::SerializeShaderLibraryDescription(FShaderLibraryCaptureOutput(Captured));
	FShaderLibraryCaptureOutput Reordered = Captured;
	Reordered.Maps.Swap(0, 1);
	Reordered.Maps.Swap(0, 2);
	Test.TestTrue(TEXT("Description hash is canonical across map arrival order"),
		Encoded.GetHash() == UE::Cook::SerializeShaderLibraryDescription(MoveTemp(Reordered)).GetHash());
	FShaderLibraryCaptureOutput Parsed;
	if (!Test.TestTrue(TEXT("Production description parser accepts producer output"),
		UE::Cook::ParseShaderLibraryDescription(Encoded, Parsed)))
	{
		return false;
	}
	Test.TestTrue(TEXT("Package identity roundtrips"), Parsed.PackageName == Captured.PackageName);
	Test.TestEqual(TEXT("Duplicate identical map contribution is canonicalized"), Parsed.Maps.Num(), 2);
	if (Parsed.Maps.Num() == 2)
	{
		Test.TestTrue(TEXT("First canonical map is Global"), Parsed.Maps[0].LibraryName == TEXT("Global"));
		Test.TestTrue(TEXT("Second canonical map is Lyra"), Parsed.Maps[1].LibraryName == TEXT("Lyra"));
		Test.TestEqual(TEXT("Semantic shader slot order is not sorted by hash"), Parsed.Maps[1].Shaders[0].ShaderHash.Hash, uint64(30));
		Test.TestEqual(TEXT("Second semantic shader slot follows first"), Parsed.Maps[1].Shaders[1].ShaderHash.Hash, uint64(10));
		Test.TestTrue(TEXT("Selected original resource identity roundtrips"),
			Parsed.Maps[1].Shaders[0].RawHash == Captured.Maps[0].Shaders[0].RawHash);
		Test.TestEqual(TEXT("A map without recorded uses reads as one default use per shader"), Parsed.Maps[0].Uses.Num(), 1);
		if (Test.TestEqual(TEXT("Uses follow the shaders"), Parsed.Maps[1].Uses.Num(), 2))
		{
			Test.TestTrue(TEXT("Repeated contributions union their shader types"), Parsed.Maps[1].Uses[0].Types == TArray<uint64>({3, 5}));
			Test.TestTrue(TEXT("Repeated contributions combine their pipeline usage"),
				Parsed.Maps[1].Uses[0].PipelineUsage == EShaderPipelineUsageFlags::SupportsNullPixelShader);
			Test.TestTrue(TEXT("Shader types roundtrip"), Parsed.Maps[1].Uses[1].Types == TArray<uint64>({7}));
			Test.TestTrue(TEXT("Of two known platform hashes the smaller is kept"), Parsed.Maps[1].Uses[1].PlatformHash.Size == 2
				&& Parsed.Maps[1].Uses[1].PlatformHash.Bytes[0] == 0x01);
			Test.TestTrue(TEXT("A known platform hash wins over an unknown one"), Parsed.Maps[1].Uses[0].PlatformHash.Size == 1
				&& Parsed.Maps[1].Uses[0].PlatformHash.Bytes[0] == 0x05);
		}
	}
	Test.TestEqual(TEXT("Map hash projection uses canonical unique rows"),
		UE::Cook::GetShaderLibraryDescriptionMapHashes(Parsed).Num(), 2);
	FShaderLibraryCaptureOutput ChangedRaw = Parsed;
	ChangedRaw.Maps[1].Shaders[0].RawHash = Descriptor(30, 0x41).RawHash;
	const FCbObject ChangedRawDescription = UE::Cook::SerializeShaderLibraryDescription(FShaderLibraryCaptureOutput(ChangedRaw));
	Test.TestTrue(TEXT("Same logical map and shader hashes detect changed original resource bytes"),
		ChangedRawDescription.GetHash() != Encoded.GetHash());
	FShaderLibraryCaptureOutput ParsedChangedRaw;
	if (Test.TestTrue(TEXT("Byte-only changed description parses"),
		UE::Cook::ParseShaderLibraryDescription(ChangedRawDescription, ParsedChangedRaw)))
	{
		Test.TestEqual(TEXT("Byte-only edit keeps the logical map identity"),
			ParsedChangedRaw.Maps[1].ResourceHash.Hash, Parsed.Maps[1].ResourceHash.Hash);
		Test.TestTrue(TEXT("Byte-only edit retains its exact selected RawHash"),
			ParsedChangedRaw.Maps[1].Shaders[0].RawHash == ChangedRaw.Maps[1].Shaders[0].RawHash);
	}
	const FIoHash NoDescriptionHash = UE::Cook::GetNoShaderLibraryDescriptionHash();
	Test.TestTrue(TEXT("No-description identity is distinct from a description's"),
		!NoDescriptionHash.IsZero() && NoDescriptionHash != Encoded.GetHash());
	FCbWriter InvalidVersion;
	InvalidVersion.BeginObject();
	InvalidVersion << "version" << uint32(99);
	InvalidVersion << "package" << Captured.PackageName.ToString();
	InvalidVersion.BeginArray("maps"); InvalidVersion.EndArray();
	InvalidVersion.EndObject();
	Test.TestFalse(TEXT("Unsupported description schema is rejected"),
		UE::Cook::ParseShaderLibraryDescription(InvalidVersion.Save().AsObject(), Parsed));

	// One shader map with one shader, column by column, so that each column can be damaged on its own.
	struct FColumns
	{
		TArray<uint8> Hashes, RawHashes, UncompressedSizes, CompressedSizes, Frequencies, Usages, Types, PlatformHashes;
		bool bPlatformHashes = true;
	};
	FColumns Valid;
	Valid.Hashes.Init(1, 8);
	Valid.RawHashes.Init(2, 20);
	Valid.UncompressedSizes.Init(3, 4);
	Valid.CompressedSizes.Init(4, 4);
	Valid.Frequencies = {uint8(SF_Vertex)};
	Valid.Usages = {0};
	Valid.Types = {2, 0, 5, 0, 0, 0, 0, 0, 0, 0, 6, 0, 0, 0, 0, 0, 0, 0};
	Valid.PlatformHashes = {2, 0xAA, 0xBB};
	auto ParsesColumns = [&Test, &Captured](const FColumns& Columns)
	{
		FCbWriter Writer;
		Writer.BeginObject();
		Writer << "version" << UE::Cook::ShaderLibraryDescriptionVersion;
		Writer << "package" << Captured.PackageName.ToString();
		Writer.BeginArray("maps");
		Writer.BeginObject();
		Writer << "library" << FString(TEXT("Lyra"));
		Writer << "format" << FString(TEXT("PCD3D_SM6-PCD3D_SM6"));
		Writer << "maphash" << uint64(1);
		Writer.AddBinary("hashes", MakeMemoryView(Columns.Hashes));
		Writer.AddBinary("rawhashes", MakeMemoryView(Columns.RawHashes));
		Writer.AddBinary("usizes", MakeMemoryView(Columns.UncompressedSizes));
		Writer.AddBinary("csizes", MakeMemoryView(Columns.CompressedSizes));
		Writer.AddBinary("frequencies", MakeMemoryView(Columns.Frequencies));
		Writer.AddBinary("usages", MakeMemoryView(Columns.Usages));
		Writer.AddBinary("types", MakeMemoryView(Columns.Types));
		if (Columns.bPlatformHashes)
		{
			Writer.AddBinary("platformhashes", MakeMemoryView(Columns.PlatformHashes));
		}
		Writer.EndObject();
		Writer.EndArray();
		Writer.EndObject();
		FShaderLibraryCaptureOutput Result;
		Result.PackageName = FName(TEXT("/Game/NotReset"));
		const bool bParsed = UE::Cook::ParseShaderLibraryDescription(Writer.Save().AsObject(), Result);
		Test.TestTrue(TEXT("A rejected description leaves the output empty"), bParsed || (Result.Maps.IsEmpty() && Result.PackageName.IsNone()));
		return bParsed;
	};
	Test.TestTrue(TEXT("Hand-packed columns parse"), ParsesColumns(Valid));
	FColumns Damaged = Valid;
	Damaged.bPlatformHashes = false;
	Test.TestTrue(TEXT("Platform hashes are optional"), ParsesColumns(Damaged));
	Damaged = Valid; Damaged.Hashes.Pop();
	Test.TestFalse(TEXT("A truncated shader hash is rejected"), ParsesColumns(Damaged));
	Damaged = Valid; Damaged.RawHashes.Pop();
	Test.TestFalse(TEXT("A short column is rejected"), ParsesColumns(Damaged));
	Damaged = Valid; Damaged.UncompressedSizes.Add(0);
	Test.TestFalse(TEXT("A long column is rejected"), ParsesColumns(Damaged));
	Damaged = Valid; Damaged.RawHashes.Init(0, 20);
	Test.TestFalse(TEXT("A zero raw hash is rejected"), ParsesColumns(Damaged));
	Damaged = Valid; Damaged.CompressedSizes.Init(0, 4);
	Test.TestFalse(TEXT("A zero compressed size is rejected"), ParsesColumns(Damaged));
	Damaged = Valid; Damaged.Frequencies = {uint8(SF_NumFrequencies)};
	Test.TestFalse(TEXT("An unknown frequency is rejected"), ParsesColumns(Damaged));
	Damaged = Valid; Damaged.Types[0] = 3;
	Test.TestFalse(TEXT("A shader type count past the end is rejected"), ParsesColumns(Damaged));
	Damaged = Valid; Damaged.Types[2] = 7;
	Test.TestFalse(TEXT("Unsorted shader types are rejected"), ParsesColumns(Damaged));
	Damaged = Valid; Damaged.Types[2] = 6;
	Test.TestFalse(TEXT("Repeated shader types are rejected"), ParsesColumns(Damaged));
	Damaged = Valid; Damaged.PlatformHashes = {17};
	Damaged.PlatformHashes.AddZeroed(17);
	Test.TestFalse(TEXT("An oversized platform hash is rejected"), ParsesColumns(Damaged));
	Damaged = Valid; Damaged.PlatformHashes.Pop();
	Test.TestFalse(TEXT("A truncated platform hash is rejected"), ParsesColumns(Damaged));

	// The begin/take handoff is keyed by the actual cook context and clears on take.
	ITargetPlatform* Platform = GetTargetPlatformManagerRef().GetRunningTargetPlatform();
	if (!Test.TestTrue(TEXT("Running target platform is required for capture lifecycle checks"), Platform != nullptr))
	{
		return false;
	}
	FArchiveCookContext Context(nullptr, UE::Cook::ECookType::ByTheBook,
		UE::Cook::ECookingDLC::No, Platform, nullptr);
	TArray<FName> Formats = {FName(TEXT("PCD3D_SM6"))};
	BeginShaderLibraryCapture(&Context, Captured.PackageName, Platform, Formats);
	FShaderLibraryCaptureOutput EmptyCapture;
	Test.TestTrue(TEXT("Registered first-save capture can be taken"), TakeShaderLibraryCapture(&Context, EmptyCapture));
	Test.TestTrue(TEXT("Empty but registered capture preserves package identity"), EmptyCapture.PackageName == Captured.PackageName);
	Test.TestEqual(TEXT("No contribution remains explicitly empty"), EmptyCapture.Maps.Num(), 0);
	Test.TestFalse(TEXT("Capture is removed by the first take"), TakeShaderLibraryCapture(&Context, EmptyCapture));
	return true;
}


static bool TestShaderDescriptionReuse(FAutomationTestBase& Test)
{
	using namespace UE::Cook;
	const FString Base(TEXT("ReuseFixture"));
	const FString Library = Base + TEXT("/PluginA");
	const FString OtherLibrary = Base + TEXT("/PluginB");
	const FName FormatA(TEXT("FormatA-PlatformA"));
	const FName FormatB(TEXT("FormatB-PlatformB"));
	const FName PackageName(TEXT("/PluginA/Material"));
	const FIoHash Hash = FIoHash::HashBuffer("description", 11);
	const FIoHash OtherHash = FIoHash::HashBuffer("other", 5);
	FShaderLibraryCaptureOutput Description;
	Description.PackageName = PackageName;
	for (FName Format : { FormatA, FormatB })
	{
		FShaderLibraryCapturedMap& Map = Description.Maps.AddDefaulted_GetRef();
		Map.LibraryName = Base;
		Map.FormatName = Format;
	}
	FZenShaderCookState::FTarget State;
	State.PackagesWithShaderMaps.Add(PackageName);
	auto Reusable = [&](const FString& PackageLibrary)
	{
		return IsPackagePublishedAsCommitted(State, PackageName, &Description, Hash, Base, PackageLibrary);
	};
	Test.TestFalse(TEXT("A package that no library published is saved again"), Reusable(Library));
	State.PublishedPackages.Add(FormatA).Add(PackageName, { Hash, Library });
	Test.TestFalse(TEXT("A package that one of its formats did not publish is saved again"), Reusable(Library));
	State.PublishedPackages.Add(FormatB).Add(PackageName, { Hash, Library });
	Test.TestTrue(TEXT("A package that every format published as committed is reused"), Reusable(Library));
	Test.TestFalse(TEXT("A package that belongs to another library now is saved again"), Reusable(OtherLibrary));
	State.PublishedPackages.FindChecked(FormatB).Add(PackageName, { OtherHash, Library });
	Test.TestFalse(TEXT("A package that a format published with another description is saved again"), Reusable(Library));

	// A package that committed no description.
	const FName ShaderFree(TEXT("/PluginA/Texture"));
	Test.TestTrue(TEXT("A package without shader maps that nothing published is reused"),
		IsPackagePublishedAsCommitted(State, ShaderFree, nullptr, FIoHash(), Base, Library));
	State.PublishedPackages.FindChecked(FormatA).Add(ShaderFree, { OtherHash, Library });
	Test.TestFalse(TEXT("A package without a description that a library still publishes is saved again"),
		IsPackagePublishedAsCommitted(State, ShaderFree, nullptr, FIoHash(), Base, Library));
	Test.TestFalse(TEXT("A package that the writer holds shader maps for and that committed no description is saved again"),
		IsPackagePublishedAsCommitted(State, PackageName, nullptr, FIoHash(), Base, Library));
	return true;
}

static bool TestShaderLibrarySaveAndCommitResults(FAutomationTestBase& Test)
{
	using namespace UE::Cook;
	const FName PackageName(TEXT("/Game/SaveResultPackage"));
	const uint8 Byte = 1;
	const FIoHash DescriptionHash = FIoHash::HashBuffer(&Byte, sizeof(Byte));
	FZenShaderCookState::FTarget State;
	RecordShaderLibrarySaveResult(State, PackageName, FIoHash(), true /* bRetainedByWriter */);
	Test.TestTrue(TEXT("Diagnostic save explicitly retains the committed output"), State.PackagesRetainedByWriter.Contains(PackageName));
	Test.TestFalse(TEXT("Diagnostic capture is not accepted as written"), State.AcceptedPackageDescriptions.Contains(PackageName));
	RecordShaderLibrarySaveResult(State, PackageName, DescriptionHash, false /* bRetainedByWriter */);
	Test.TestFalse(TEXT("Writing retry clears the retained-output state"), State.PackagesRetainedByWriter.Contains(PackageName));
	Test.TestTrue(TEXT("Writing retry records its accepted description"), State.AcceptedPackageDescriptions.FindRef(PackageName) == DescriptionHash);
	RecordShaderLibrarySaveResult(State, PackageName, FIoHash(), true /* bRetainedByWriter */);
	Test.TestFalse(TEXT("Later diagnostic save clears the prior accepted description"), State.AcceptedPackageDescriptions.Contains(PackageName));
	RecordShaderLibrarySaveResult(State, PackageName, FIoHash(), false /* bRetainedByWriter */);
	Test.TestFalse(TEXT("Failure or missing capture clears the retained-output state"), State.PackagesRetainedByWriter.Contains(PackageName));
	Test.TestFalse(TEXT("Missing capture is not an accepted save"), State.AcceptedPackageDescriptions.Contains(PackageName));

	State.PackageReferences.Add(PackageName, { EPackageReferenceType::Cook, true /* bCurrent */ });
	ApplyShaderLibraryCommitResult(State, PackageName, ECookResult::Succeeded);
	Test.TestTrue(TEXT("A succeeded commit keeps the reference"), State.PackageReferences.FindChecked(PackageName).Type == EPackageReferenceType::Cook
		&& State.PackageReferences.FindChecked(PackageName).bCurrent && State.FailedCurrentPackages.IsEmpty());
	ApplyShaderLibraryCommitResult(State, PackageName, ECookResult::NotAttempted);
	Test.TestTrue(TEXT("Build-only commit is not a required shader reference"),
		State.PackageReferences.FindChecked(PackageName).Type == EPackageReferenceType::Unreferenced);
	Test.TestFalse(TEXT("Build-only commit has no current accepted shader save"), State.PackageReferences.FindChecked(PackageName).bCurrent);
	Test.TestFalse(TEXT("Build-only commit is not a failed shader save"), State.FailedCurrentPackages.Contains(PackageName));
	ApplyShaderLibraryCommitResult(State, PackageName, ECookResult::Failed);
	Test.TestTrue(TEXT("A failed save is recorded as failed"), State.FailedCurrentPackages.Contains(PackageName));
	return true;
}

/**
 * An oplog in memory that keeps an attachment only while an op names it, as a store with garbage collection does.
 * An op that names an attachment which the oplog does not hold and the op does not bring is refused.
 * An attachment that the oplog already holds is kept; the one that an op brings for the same hash is dropped.
 */
class FTestShaderLibraryOplog final : public UE::Cook::IShaderLibraryOplog
{
public:
	TMap<FString, FCbObject> Ops;
	TMap<FIoHash, FSharedBuffer> Attachments;
	/** Attachments that ops outside the fixture name: the shader descriptions of package ops. */
	TSet<FIoHash> Pinned;
	/** The number of appends that succeed before every further one fails. Negative: none fails. */
	int32 AppendsBeforeFailure = INDEX_NONE;
	int32 NumAppends = 0;

	virtual bool GetOps(TConstArrayView<FString> Keys, FStringView /*Fields*/, TArray<FCbObject>& OutOps) override
	{
		OutOps.Reset();
		for (const FString& Key : Keys)
		{
			OutOps.Add(Ops.FindRef(Key));
		}
		return true;
	}

	virtual void ReadAttachments(TConstArrayView<FIoHash> RawHashes,
		TFunctionRef<void(const FIoHash& RawHash, TIoStatusOr<FIoBuffer> Result)> Callback) override
	{
		for (const FIoHash& RawHash : RawHashes)
		{
			if (const FSharedBuffer* Bytes = Attachments.Find(RawHash))
			{
				Callback(RawHash, FIoBuffer(FIoBuffer::Clone, Bytes->GetData(), Bytes->GetSize()));
			}
			else
			{
				Callback(RawHash, FIoStatus(EIoErrorCode::NotFound));
			}
		}
	}

	virtual FIoStatus AppendOp(FCbPackage&& Op) override
	{
		if (AppendsBeforeFailure >= 0 && NumAppends >= AppendsBeforeFailure)
		{
			return FIoStatus(EIoErrorCode::WriteError, TEXT("The fixture stopped the cook"));
		}
		TMap<FIoHash, FSharedBuffer> Brought;
		for (const FCbAttachment& Attachment : Op.GetAttachments())
		{
			if (!Attachment.IsCompressedBinary())
			{
				return FIoStatus(EIoErrorCode::WriteError, TEXT("The fixture takes compressed attachments only"));
			}
			Brought.Add(Attachment.GetHash(), Attachment.AsCompressedBinary().Decompress());
		}
		bool bMissing = false;
		Op.GetObject().IterateAttachments([&](FCbFieldView Field)
			{
				bMissing |= !Brought.Contains(Field.AsAttachment()) && !Attachments.Contains(Field.AsAttachment());
			});
		if (bMissing)
		{
			return FIoStatus(EIoErrorCode::WriteError, TEXT("The op names an attachment that the oplog does not hold"));
		}
		for (TPair<FIoHash, FSharedBuffer>& Attachment : Brought)
		{
			if (!Attachments.Contains(Attachment.Key))
			{
				Attachments.Add(Attachment.Key, MoveTemp(Attachment.Value));
			}
		}
		Ops.Add(FString(Op.GetObject()["key"].AsString()), Op.GetObject());
		++NumAppends;
		return FIoStatus::Ok;
	}

	/** Drops every attachment that no op names. */
	void CollectGarbage()
	{
		const TSet<FIoHash> Named = GetNamedAttachments();
		for (auto It = Attachments.CreateIterator(); It; ++It)
		{
			if (!Named.Contains(It.Key()))
			{
				It.RemoveCurrent();
			}
		}
	}

	TSet<FIoHash> GetNamedAttachments() const
	{
		TSet<FIoHash> Named = Pinned;
		for (const TPair<FString, FCbObject>& Op : Ops)
		{
			Op.Value.IterateAttachments([&Named](FCbFieldView Field) { Named.Add(Field.AsAttachment()); });
		}
		return Named;
	}

	/** The hashes of the live ops by key: a retired op and an absent one are the same. */
	TMap<FString, FIoHash> GetLiveOps() const
	{
		TMap<FString, FIoHash> Live;
		for (const TPair<FString, FCbObject>& Op : Ops)
		{
			if (UE::Cook::IsLiveShaderLibraryOp(Op.Value))
			{
				Live.Add(Op.Key, Op.Value.GetHash());
			}
		}
		return Live;
	}
};

static bool TestPackageShaderLibraryNames(FAutomationTestBase& Test)
{
	using namespace UE::Cook;
	const FString Base(TEXT("LibraryNameFixture"));
	const FString Rest = Base + TEXT("/");
	Test.TestTrue(TEXT("A package outside every plugin is in the library of the rest"),
		MakePackageShaderLibraryName(Base, FName(TEXT("/Game/Any")), true /* bSplitByPlugin */) == Rest);
	const TArray<TSharedRef<IPlugin>> ContentPlugins = IPluginManager::Get().GetEnabledPluginsWithContent();
	if (ContentPlugins.IsEmpty())
	{
		Test.AddInfo(TEXT("Skipping the plugin library names: the editor that runs the test has no content plugin enabled."));
		return true;
	}
	const FString PluginName = ContentPlugins[0]->GetName();
	const FName PluginPackage(*(TEXT("/") + PluginName + TEXT("/Any")));
	Test.TestTrue(TEXT("A package of an enabled content plugin is in that plugin's library"),
		MakePackageShaderLibraryName(Base, PluginPackage, true /* bSplitByPlugin */) == Base + TEXT("/") + PluginName);
	Test.TestTrue(TEXT("Without the split it is in the library of the rest"),
		MakePackageShaderLibraryName(Base, PluginPackage, false /* bSplitByPlugin */) == Rest);
	return true;
}

/** Publishes package libraries to an oplog in memory, cook after cook. */
static bool TestPackageLibraryPublication(FAutomationTestBase& Test)
{
	using namespace UE::Cook;
	const FString Base(TEXT("PublicationFixture"));
	const FName Format(TEXT("PCD3D_SM6-PCD3D_SM6"));
	const FString LibraryRest = Base + TEXT("/");
	const FString LibraryPlugin = Base + TEXT("/Plugin");
	const FString IndexKey = MakeShaderLibraryIndexOpKey(Format, FStringView());
	const FString RestKey = MakeZenShaderLibraryOpKey(LibraryRest, Format);
	const FString PluginKey = MakeZenShaderLibraryOpKey(LibraryPlugin, Format);
	TArray<FShaderLibraryStageMetadata> Stages;
	Stages.AddDefaulted();
	Stages[0].Name = TEXT("ShaderArchive-PublicationFixture-PCD3D_SM6-PCD3D_SM6.ushaderbytecode");
	Stages[0].FormatName = Format;
	const TArray<FString> Destinations = { TEXT("../../../PublicationFixture/Content/") + Stages[0].Name };
	const FString ProjectChunkDirectory(TEXT("PublicationFixture/Content"));

	// Every stored form of a shader that a description of the fixture names, and every description, by hash.
	TMap<FIoHash, FCompositeBuffer> Forms;
	TMap<FIoHash, FShaderLibraryCaptureOutput> Descriptions;
	FTestShaderLibraryOplog Seed;
	auto Shader = [&Forms](uint64 ShaderHash, uint8 Byte)
	{
		TArray<uint8> Bytes;
		Bytes.Init(Byte, 16);
		FShaderLibraryResourceDescriptor Result;
		Result.ShaderHash.Hash = ShaderHash;
		Result.RawHash = FIoHash::HashBuffer(Bytes.GetData(), Bytes.Num());
		Result.UncompressedSize = 16;
		Result.CompressedSize = 4;
		Result.Frequency = SF_Vertex;
		Forms.Add(Result.RawHash, FCompositeBuffer(FSharedBuffer::Clone(Bytes.GetData(), Bytes.Num())));
		return Result;
	};
	// The member that a package with one shader map is, with its description committed to the seed oplog.
	auto Package = [&](const TCHAR* Name, uint64 MapHash, TArray<FShaderLibraryResourceDescriptor> Shaders)
	{
		FShaderLibraryCaptureOutput Description;
		Description.PackageName = FName(Name);
		FShaderLibraryCapturedMap& Map = Description.Maps.AddDefaulted_GetRef();
		Map.LibraryName = Base;
		Map.FormatName = Format;
		Map.ResourceHash.Hash = MapHash;
		Map.Shaders = MoveTemp(Shaders);
		Map.Uses.SetNum(Map.Shaders.Num());
		const FCbObject Committed = SerializeShaderLibraryDescription(FShaderLibraryCaptureOutput(Description));
		Seed.Attachments.Add(Committed.GetHash(), Committed.GetBuffer().ToShared());
		Seed.Pinned.Add(Committed.GetHash());
		Descriptions.Add(Committed.GetHash(), MoveTemp(Description));
		return FShaderLibraryMember{ FName(Name), Committed.GetHash(), EPackageReferenceType::Stage };
	};
	const FShaderLibraryResourceDescriptor SharedShader = Shader(12, 0x02);
	const FShaderLibraryResourceDescriptor SharedShaderOtherForm = Shader(12, 0x22);
	const FShaderLibraryMember RestA = Package(TEXT("/game/a"), 201, { Shader(11, 0x01), SharedShader });
	const FShaderLibraryMember RestB = Package(TEXT("/game/b"), 202, { SharedShader, Shader(13, 0x03) });
	const FShaderLibraryMember PluginA = Package(TEXT("/plugin/a"), 203, { SharedShader, Shader(14, 0x04) });
	const FShaderLibraryMember RestAChanged = Package(TEXT("/game/a"), 201, { Shader(11, 0x09), SharedShader });
	const FShaderLibraryMember RestOtherForm = Package(TEXT("/game/c"), 204, { SharedShaderOtherForm, Shader(15, 0x05) });

	using FMembers = TMap<FString, TArray<FShaderLibraryMember>>;
	FString Error;
	// One cook of the packages in Members. The cook saves a package again, and so holds its stored shaders, unless
	// the library that the package belongs to published it with the description it has now.
	auto CookAs = [&](FTestShaderLibraryOplog& Oplog, const FString& BaseName, const FMembers& Members, FStringView DlcName)
	{
		FZenShaderCookState::FTarget State;
		State.DlcName = DlcName;
		TArray<FUnreadableShaderLibraryInput> Unreadable;
		if (!ReadPublishedPackageLibraries(State, Oplog, BaseName, MakeArrayView(&Format, 1), Unreadable, Error))
		{
			return false;
		}
		const TMap<FName, FPublishedPackage>* PublishedPackages = State.PublishedPackages.Find(Format);
		TMap<FIoHash, FCompositeBuffer> StoredResources;
		for (const TPair<FString, TArray<FShaderLibraryMember>>& Library : Members)
		{
			for (const FShaderLibraryMember& Member : Library.Value)
			{
				const FPublishedPackage* Published = PublishedPackages ? PublishedPackages->Find(Member.PackageName) : nullptr;
				if (Published && Published->Holds(Member.DescriptionHash, Library.Key))
				{
					continue;
				}
				for (const FShaderLibraryResourceDescriptor& Stored : Descriptions.FindChecked(Member.DescriptionHash).Maps[0].Shaders)
				{
					StoredResources.Add(Stored.RawHash, Forms.FindChecked(Stored.RawHash));
				}
			}
		}
		FShaderLibraryPublicationSource Source;
		Source.LibraryName = BaseName;
		Source.FormatName = Format;
		Source.ResourceHeaderSize = 12;
		Source.StageViews = Stages;
		// The chunks of a plugin's library are named in the directory of the plugin, the others in that of the project.
		TMap<FString, FString> ChunkDirectories;
		for (const TPair<FString, TArray<FShaderLibraryMember>>& Pair : Members)
		{
			const FString PluginName = GetPackageShaderLibraryPlugin(BaseName, Pair.Key);
			ChunkDirectories.Add(Pair.Key, PluginName.IsEmpty() ? ProjectChunkDirectory : TEXT("PublicationFixture/Plugins") / PluginName / TEXT("Content"));
		}
		const FPackageLibraryPlan Plan = PlanPackageShaderLibraries(State, Source, Destinations, ProjectChunkDirectory, ChunkDirectories, Members);
		const bool bPublished = PublishPackageShaderLibraries(State, Oplog, Source, Destinations, ProjectChunkDirectory, ChunkDirectories, Members, Plan, StoredResources, Error);
		Oplog.CollectGarbage();
		return bPublished;
	};
	auto Cook = [&](FTestShaderLibraryOplog& Oplog, const FMembers& Members) { return CookAs(Oplog, Base, Members, FStringView() /* DlcName */); };
	// The index that Oplog holds; an empty one when it holds none.
	auto LoadIndex = [&](const FTestShaderLibraryOplog& Oplog)
	{
		FShaderLibraryIndex Index;
		const FCbObject* Op = Oplog.Ops.Find(IndexKey);
		if (Op && IsLiveShaderLibraryOp(*Op))
		{
			Test.TestTrue(TEXT("A published index loads"), LoadShaderLibraryIndexOp(*Op, Index));
		}
		return Index;
	};
	// Every cook that stops after some of the appends of a publication leaves an oplog from which the next cook
	// publishes what the cook that was not stopped published.
	auto TestStoppedCooks = [&](const TCHAR* What, const FTestShaderLibraryOplog& Start, const FMembers& Members, const FTestShaderLibraryOplog& Expected)
	{
		// A publication appends far fewer ops than this: a cook that still fails does so for another reason.
		constexpr int32 MaxStops = 64;
		for (int32 Stop = 0; ; ++Stop)
		{
			if (!Test.TestTrue(FString::Printf(TEXT("%s: the cook that is not stopped publishes: %s"), What, *Error), Stop <= MaxStops))
			{
				return;
			}
			FTestShaderLibraryOplog Oplog = Start;
			Oplog.NumAppends = 0;
			Oplog.AppendsBeforeFailure = Stop;
			if (Cook(Oplog, Members))
			{
				Test.TestTrue(FString::Printf(TEXT("%s: the cook appends"), What), Stop > 0);
				break;
			}
			Oplog.AppendsBeforeFailure = INDEX_NONE;
			const bool bPublished = Cook(Oplog, Members);
			Test.TestTrue(FString::Printf(TEXT("%s: the cook after one stopped at append %d publishes: %s"), What, Stop, *Error), bPublished);
			Test.TestTrue(FString::Printf(TEXT("%s: the cook after one stopped at append %d leaves the ops of an unstopped cook"), What, Stop),
				Oplog.GetLiveOps().OrderIndependentCompareEqual(Expected.GetLiveOps()));
		}
	};

	Test.PushContext(TEXT("FirstCook"));
	FMembers AllMembers;
	AllMembers.Add(LibraryRest, { RestA, RestB });
	AllMembers.Add(LibraryPlugin, { PluginA });
	FTestShaderLibraryOplog Full = Seed;
	if (!Test.TestTrue(TEXT("The first cook publishes"), Cook(Full, AllMembers)))
	{
		Test.AddError(Error);
		Test.PopContext();
		return false;
	}
	Test.TestEqual(TEXT("The first cook appends the index, each library and the index again"), Full.NumAppends, 4);
	const FShaderLibraryIndex FullIndex = LoadIndex(Full);
	Test.TestTrue(TEXT("The index lists the libraries of the base library"), FullIndex.BaseLibraryName == Base
		&& FullIndex.Libraries == TArray<FString>({ LibraryRest, LibraryPlugin }) && !FullIndex.InputHash.IsZero());
	Test.TestTrue(TEXT("The index lists the Stage"), FullIndex.Stages.Num() == 1 && FullIndex.Stages[0].Name == Stages[0].Name
		&& FullIndex.Stages[0].ChunkId == INDEX_NONE && FullIndex.ResourceHeaderSize == 12);
	auto FirstChunkName = [&Full](const FString& Key)
	{
		return FString(Full.Ops.FindChecked(Key)["bulkdata"].AsArrayView().CreateViewIterator().AsObjectView()["filename"].AsString());
	};
	Test.TestEqual(TEXT("The chunk of the index is named in the directory of the project"), FirstChunkName(IndexKey),
		ProjectChunkDirectory / TEXT("ShaderLibraryIndex-") + Format.ToString() + TEXT(".ushaderindex"));
	Test.TestEqual(TEXT("The library of no plugin is named by the base library in the directory of the project"), FirstChunkName(RestKey),
		ProjectChunkDirectory / TEXT("ShaderArchive-") + Base + TEXT("-") + Format.ToString() + TEXT(".ushaderheader"));
	Test.TestEqual(TEXT("The library of a plugin is named by the plugin in its directory"), FirstChunkName(PluginKey),
		FString(TEXT("PublicationFixture/Plugins/Plugin/Content/ShaderArchive-Plugin-")) + Format.ToString() + TEXT(".ushaderheader"));
	{
		FZenShaderCookState::FTarget State;
		TArray<FUnreadableShaderLibraryInput> Unreadable;
		Test.TestTrue(TEXT("What was published reads back"), ReadPublishedPackageLibraries(State, Full, Base, MakeArrayView(&Format, 1), Unreadable, Error)
			&& Unreadable.IsEmpty());
		const TMap<FName, FPublishedPackage>* Published = State.PublishedPackages.Find(Format);
		Test.TestTrue(TEXT("Every package reads back with its description and its library"), Published && Published->Num() == 3
			&& Published->FindRef(RestA.PackageName).DescriptionHash == RestA.DescriptionHash
			&& Published->FindRef(RestB.PackageName).Library == LibraryRest
			&& Published->FindRef(PluginA.PackageName).Library == LibraryPlugin);
		Test.TestTrue(TEXT("The library ops read back"), State.PublishedOps.Contains(RestKey) && State.PublishedOps.Contains(PluginKey));
	}
	FTestShaderLibraryOplog Again = Full;
	Test.TestTrue(TEXT("A cook of the same packages publishes nothing"), Cook(Again, AllMembers) && Again.NumAppends == Full.NumAppends);
	TestStoppedCooks(TEXT("First cook"), Seed, AllMembers, Full);
	{
		// The cook of a DLC and the cook of the project in one oplog, as the import of the DLC's oplog into the project's leaves them.
		const FString Dlc(TEXT("PublicationDlc"));
		const FString DlcLibrary = Dlc + TEXT("/");
		const FString DlcIndexKey = MakeShaderLibraryIndexOpKey(Format, Dlc);
		const FString DlcLibraryKey = MakeZenShaderLibraryOpKey(DlcLibrary, Format);
		Test.TestEqual(TEXT("The index of a DLC is named by the DLC"), DlcIndexKey, FString(TEXT("ShaderLibraryIndex-publicationdlc-pcd3d_sm6-pcd3d_sm6")));
		FTestShaderLibraryOplog WithDlc = Full;
		Test.TestTrue(TEXT("A DLC publishes beside a project"), CookAs(WithDlc, Dlc, { { DlcLibrary, { RestOtherForm } } }, Dlc));
		FShaderLibraryIndex DlcIndex;
		const FCbObject* DlcIndexOp = WithDlc.Ops.Find(DlcIndexKey);
		Test.TestTrue(TEXT("The DLC has an index of its own"), DlcIndexOp && IsLiveShaderLibraryOp(*DlcIndexOp)
			&& LoadShaderLibraryIndexOp(*DlcIndexOp, DlcIndex) && DlcIndex.BaseLibraryName == Dlc
			&& DlcIndex.Libraries == TArray<FString>({ DlcLibrary }) && !DlcIndex.InputHash.IsZero());
		Test.TestTrue(TEXT("The DLC leaves what the project published"), WithDlc.Ops.FindChecked(IndexKey).Equals(Full.Ops.FindChecked(IndexKey))
			&& WithDlc.Ops.FindChecked(RestKey).Equals(Full.Ops.FindChecked(RestKey))
			&& WithDlc.Ops.FindChecked(PluginKey).Equals(Full.Ops.FindChecked(PluginKey)));
		const int32 NumAppendsWithDlc = WithDlc.NumAppends;
		Test.TestTrue(TEXT("A cook of the project leaves what the DLC published"), Cook(WithDlc, AllMembers) && WithDlc.NumAppends == NumAppendsWithDlc
			&& IsLiveShaderLibraryOp(WithDlc.Ops.FindChecked(DlcIndexKey)) && IsLiveShaderLibraryOp(WithDlc.Ops.FindChecked(DlcLibraryKey)));
	}

	Test.PopContext();
	Test.PushContext(TEXT("ChangedPackage"));
	// A package whose shaders changed: its library alone is built again.
	FMembers ChangedMembers = AllMembers;
	ChangedMembers.FindChecked(LibraryRest)[0] = RestAChanged;
	FTestShaderLibraryOplog Changed = Full;
	Test.TestTrue(TEXT("A cook with a changed package publishes"), Cook(Changed, ChangedMembers));
	Test.TestEqual(TEXT("It appends the index, the library of the package and the index again"), Changed.NumAppends - Full.NumAppends, 3);
	Test.TestTrue(TEXT("The other library keeps its op"), Changed.Ops.FindChecked(PluginKey).GetHash() == Full.Ops.FindChecked(PluginKey).GetHash());
	Test.TestTrue(TEXT("The library of the package has another op"), Changed.Ops.FindChecked(RestKey).GetHash() != Full.Ops.FindChecked(RestKey).GetHash());
	Test.TestTrue(TEXT("The index is published from other inputs"), LoadIndex(Changed).InputHash != FullIndex.InputHash);
	Test.TestTrue(TEXT("The stored shader that no package names any more is dropped, the new one is kept"),
		!Changed.Attachments.Contains(Shader(11, 0x01).RawHash) && Changed.Attachments.Contains(Shader(11, 0x09).RawHash));
	TestStoppedCooks(TEXT("Changed package"), Full, ChangedMembers, Changed);

	Test.PopContext();
	Test.PushContext(TEXT("SecondStoredForm"));
	// A second stored form of a shader: the library keeps both, so either can be selected without a save.
	FMembers TwoFormMembers = AllMembers;
	TwoFormMembers.FindChecked(LibraryRest).Add(RestOtherForm);
	FTestShaderLibraryOplog TwoForms = Full;
	Test.TestTrue(TEXT("A cook with a package that stored another form of a shader publishes"), Cook(TwoForms, TwoFormMembers));
	Test.TestTrue(TEXT("The library keeps both stored forms"), TwoForms.GetNamedAttachments().Contains(SharedShader.RawHash)
		&& TwoForms.GetNamedAttachments().Contains(SharedShaderOtherForm.RawHash));
	FTestShaderLibraryOplog FirstFormOnly = TwoForms;
	Test.TestTrue(FString::Printf(TEXT("The packages of one form alone publish without a save: %s"), *Error), Cook(FirstFormOnly, AllMembers));
	FMembers OtherFormMembers = AllMembers;
	OtherFormMembers.FindChecked(LibraryRest) = { RestOtherForm };
	FTestShaderLibraryOplog OtherFormOnly = TwoForms;
	Test.TestTrue(FString::Printf(TEXT("The package of the other form alone publishes without a save: %s"), *Error), Cook(OtherFormOnly, OtherFormMembers));
	Test.TestTrue(TEXT("The library of the other form alone keeps that form"), OtherFormOnly.Attachments.Contains(SharedShaderOtherForm.RawHash));

	Test.PopContext();
	Test.PushContext(TEXT("Retirement"));
	// A library without members is retired, and without any library so is the index.
	FMembers RestMembers = AllMembers;
	RestMembers.Remove(LibraryPlugin);
	FTestShaderLibraryOplog RestOnly = Full;
	Test.TestTrue(TEXT("A cook without the packages of a library publishes"), Cook(RestOnly, RestMembers));
	Test.TestTrue(TEXT("The library without members is retired"), !IsLiveShaderLibraryOp(RestOnly.Ops.FindChecked(PluginKey)));
	Test.TestTrue(TEXT("The index lists the other library alone"), LoadIndex(RestOnly).Libraries == TArray<FString>({ LibraryRest }));
	Test.TestTrue(TEXT("The other library keeps its op"), RestOnly.Ops.FindChecked(RestKey).GetHash() == Full.Ops.FindChecked(RestKey).GetHash());
	TestStoppedCooks(TEXT("Dropped library"), Full, RestMembers, RestOnly);
	FTestShaderLibraryOplog Nothing = RestOnly;
	Test.TestTrue(TEXT("A cook without packages publishes"), Cook(Nothing, FMembers()));
	Test.TestTrue(TEXT("Without libraries nothing is live"), Nothing.GetLiveOps().IsEmpty());
	TestStoppedCooks(TEXT("No packages"), RestOnly, FMembers(), Nothing);
	{
		FZenShaderCookState::FTarget State;
		TArray<FUnreadableShaderLibraryInput> Unreadable;
		Test.TestTrue(TEXT("An oplog without libraries reads back as nothing published"),
			ReadPublishedPackageLibraries(State, Nothing, Base, MakeArrayView(&Format, 1), Unreadable, Error) && Unreadable.IsEmpty()
			&& State.PublishedIndexes.IsEmpty() && State.PublishedPackages.IsEmpty() && State.PublishedOps.IsEmpty());
	}

	Test.PopContext();
	Test.PushContext(TEXT("OtherBaseName"));
	// The libraries of another base name are not this cook's input, and its publication retires them.
	const FString OtherBase(TEXT("OtherPublicationFixture"));
	FMembers OtherMembers;
	OtherMembers.Add(OtherBase + TEXT("/"), { RestA, RestB });
	FTestShaderLibraryOplog Renamed = Full;
	Test.TestTrue(FString::Printf(TEXT("A cook with another base name publishes: %s"), *Error), CookAs(Renamed, OtherBase, OtherMembers, FStringView() /* DlcName */));
	Test.TestTrue(TEXT("The libraries of the previous base name are retired"), !IsLiveShaderLibraryOp(Renamed.Ops.FindChecked(RestKey))
		&& !IsLiveShaderLibraryOp(Renamed.Ops.FindChecked(PluginKey)));
	Test.TestTrue(TEXT("The index is that of the new base name"), LoadIndex(Renamed).BaseLibraryName == OtherBase
		&& LoadIndex(Renamed).Libraries == TArray<FString>({ OtherBase + TEXT("/") }));

	Test.PopContext();
	Test.PushContext(TEXT("UnreadableLibraries"));
	// What the oplog holds but the read cannot understand is not installed, and the next cook publishes over it.
	{
		FTestShaderLibraryOplog Damaged = Full;
		Damaged.Attachments.Remove(Full.Ops.FindChecked(RestKey)["records"].AsAttachment());
		FZenShaderCookState::FTarget State;
		TArray<FUnreadableShaderLibraryInput> Unreadable;
		Test.TestTrue(TEXT("A read with a library whose records are gone succeeds"),
			ReadPublishedPackageLibraries(State, Damaged, Base, MakeArrayView(&Format, 1), Unreadable, Error));
		Test.TestTrue(TEXT("The library whose records are gone is named"), Unreadable.Num() == 1 && Unreadable[0].Key == RestKey);
		Test.TestTrue(TEXT("The library whose records are gone is not installed"), !State.PublishedOps.Contains(RestKey)
			&& !State.PublishedPackages.FindChecked(Format).Contains(RestA.PackageName));
		Test.TestTrue(TEXT("The other library is installed"), State.PublishedOps.Contains(PluginKey)
			&& State.PublishedPackages.FindChecked(Format).Contains(PluginA.PackageName) && State.PublishedIndexes.Contains(Format));
		Test.TestTrue(FString::Printf(TEXT("The next cook publishes: %s"), *Error), Cook(Damaged, AllMembers));
		Test.TestTrue(TEXT("The next cook publishes the library whose records were gone again"), Damaged.GetLiveOps().OrderIndependentCompareEqual(Full.GetLiveOps()));

		Damaged = Full;
		Damaged.Attachments.Remove(Full.Ops.FindChecked(RestKey)["metadata"].AsAttachment());
		Test.TestTrue(TEXT("A read with a library whose metadata is gone succeeds"),
			ReadPublishedPackageLibraries(State, Damaged, Base, MakeArrayView(&Format, 1), Unreadable, Error));
		Test.TestTrue(TEXT("The library whose metadata is gone is named and installed with its packages and without its op"),
			Unreadable.Num() == 1 && Unreadable[0].Key == RestKey
			&& Unreadable[0].Reason.Contains(TEXT("Cannot read published ShaderLibrary metadata"))
			&& !State.PublishedOps.Contains(RestKey) && State.PublishedPackages.FindChecked(Format).Contains(RestA.PackageName));
		Test.TestTrue(TEXT("The library beside it is installed"), State.PublishedOps.Contains(PluginKey)
			&& State.PublishedPackages.FindChecked(Format).Contains(PluginA.PackageName));
		Test.TestTrue(FString::Printf(TEXT("The cook after the metadata was gone publishes: %s"), *Error), Cook(Damaged, AllMembers));
		Test.TestTrue(TEXT("The cook after the metadata was gone publishes the library again"), Damaged.GetLiveOps().OrderIndependentCompareEqual(Full.GetLiveOps())
			&& Damaged.Attachments.Contains(Full.Ops.FindChecked(RestKey)["metadata"].AsAttachment()));

		Damaged = Full;
		{
			FCbWriter WithoutMetadata;
			WithoutMetadata.BeginObject();
			for (FCbFieldView Field : Full.Ops.FindChecked(RestKey))
			{
				if (Field.GetName() != UTF8TEXTVIEW("metadata"))
				{
					WithoutMetadata.AddField(Field.GetName(), Field);
				}
			}
			WithoutMetadata.EndObject();
			Damaged.Ops.Add(RestKey, WithoutMetadata.Save().AsObject());
		}
		Test.TestTrue(TEXT("A read with a library whose op names no metadata succeeds"),
			ReadPublishedPackageLibraries(State, Damaged, Base, MakeArrayView(&Format, 1), Unreadable, Error));
		Test.TestTrue(TEXT("The library whose op names no metadata is named and installed with its packages and without its op"),
			Unreadable.Num() == 1 && Unreadable[0].Key == RestKey
			&& Unreadable[0].Reason == PublishedShaderLibraryOpWithoutMetadata
			&& !State.PublishedOps.Contains(RestKey) && State.PublishedPackages.FindChecked(Format).Contains(RestA.PackageName));
		Test.TestTrue(FString::Printf(TEXT("The cook after an op that names no metadata publishes: %s"), *Error), Cook(Damaged, AllMembers));
		Test.TestTrue(TEXT("The cook after an op that names no metadata publishes the library again"), Damaged.GetLiveOps().OrderIndependentCompareEqual(Full.GetLiveOps()));

		Damaged = Full;
		Damaged.Attachments[Full.Ops.FindChecked(RestKey)["metadata"].AsAttachment()] = FSharedBuffer::Clone("damaged", 7);
		Test.TestTrue(TEXT("A cook cannot replace metadata that the store holds damaged, and fails"),
			!Cook(Damaged, AllMembers) && Error.Contains(TEXT("still fails after publication: Hash mismatch for published ShaderLibrary metadata")));

		FShaderLibraryIndex OtherVersion;
		FCbWriter Writer;
		Writer.BeginObject();
		for (FCbFieldView Field : Full.Ops.FindChecked(IndexKey))
		{
			if (Field.GetName() == UTF8TEXTVIEW("version"))
			{
				Writer << "version" << uint32(ShaderLibraryPublicationVersion + 1);
			}
			else
			{
				Writer.AddField(Field.GetName(), Field);
			}
		}
		Writer.EndObject();
		Damaged = Full;
		Damaged.Ops.Add(IndexKey, Writer.Save().AsObject());
		Test.TestFalse(TEXT("An index of another version is refused"), LoadShaderLibraryIndexOp(Damaged.Ops.FindChecked(IndexKey), OtherVersion));
		Test.TestTrue(TEXT("A read with an index of another version succeeds"),
			ReadPublishedPackageLibraries(State, Damaged, Base, MakeArrayView(&Format, 1), Unreadable, Error));
		Test.TestTrue(TEXT("An index of another version is named and installed with its library names only"), Unreadable.Num() == 1 && Unreadable[0].Key == IndexKey
			&& State.PublishedIndexes.FindChecked(Format).Libraries == LoadIndex(Full).Libraries
			&& State.PublishedIndexes.FindChecked(Format).Stages.IsEmpty() && State.PublishedPackages.IsEmpty() && State.PublishedOps.IsEmpty());
		FTestShaderLibraryOplog WithoutLibraries = Damaged;
		Test.TestTrue(FString::Printf(TEXT("A cook without libraries after an index of another version publishes: %s"), *Error), Cook(WithoutLibraries, FMembers()));
		Test.TestTrue(TEXT("A cook without libraries retires an index of another version and the libraries it lists"), WithoutLibraries.GetLiveOps().IsEmpty());
		Test.TestTrue(FString::Printf(TEXT("The cook after an index of another version publishes: %s"), *Error), Cook(Damaged, AllMembers));
		Test.TestTrue(TEXT("The cook after an index of another version publishes every library again"), Damaged.GetLiveOps().OrderIndependentCompareEqual(Full.GetLiveOps()));
	}
	Test.PopContext();
	return true;
}

static bool TestShaderLibraryMemberSelection(FAutomationTestBase& Test)
{
	using namespace UE::Cook;
	const FString Base(TEXT("MemberSelectionLibrary"));
	const FName Format(TEXT("PCD3D_SM6-PCD3D_SM6"));
	const FString Library = MakePackageShaderLibraryName(Base, FName(TEXT("/Game/Any")), false /* bSplitByPlugin */);
	auto Hash = [](uint8 Byte) { return FIoHash::HashBuffer(&Byte, 1); };
	auto Reference = [](EPackageReferenceType Type, bool bCurrent)
	{
		FZenShaderCookState::FTarget::FPackageReference Result;
		Result.Type = Type;
		Result.bCurrent = bCurrent;
		return Result;
	};
	const FName Saved(TEXT("/game/saved"));
	const FName Reused(TEXT("/game/reused"));
	const FName CookOnly(TEXT("/game/cookonly"));
	const FName NoMaps(TEXT("/game/nomaps"));
	const FName Carried(TEXT("/game/carried"));
	const FName CarriedChanged(TEXT("/game/carriedchanged"));
	const FName CarriedElsewhere(TEXT("/game/carriedelsewhere"));
	const FName Failed(TEXT("/game/failed"));
	const FName Unknown(TEXT("/game/unknown"));
	FZenShaderCookState::FTarget State;
	State.PackageReferences.Add(Saved, Reference(EPackageReferenceType::Stage, true));
	State.PackageReferences.Add(Reused, Reference(EPackageReferenceType::Stage, false));
	State.PackageReferences.Add(CookOnly, Reference(EPackageReferenceType::Cook, false));
	State.PackageReferences.Add(NoMaps, Reference(EPackageReferenceType::Stage, true));
	State.PackageReferences.Add(Carried, Reference(EPackageReferenceType::Unreferenced, false));
	State.PackageReferences.Add(CarriedChanged, Reference(EPackageReferenceType::Unreferenced, false));
	State.PackageReferences.Add(CarriedElsewhere, Reference(EPackageReferenceType::Unreferenced, false));
	State.PackageReferences.Add(Failed, Reference(EPackageReferenceType::Stage, true));
	State.FailedCurrentPackages.Add(Failed);
	State.AcceptedPackageDescriptions.Add(Saved, Hash(1));
	State.AcceptedPackageDescriptions.Add(NoMaps, GetNoShaderLibraryDescriptionHash());
	TMap<FName, FPublishedPackage>& Published = State.PublishedPackages.Add(Format);
	Published.Add(Carried, { Hash(5), Library });
	Published.Add(CarriedChanged, { Hash(6), Library });
	Published.Add(CarriedElsewhere, { Hash(7), Base + TEXT("/Elsewhere") });
	TArray<FCommittedPackageRecord> Records;
	Records.Add({ Saved, Hash(1) });
	Records.Add({ Reused, Hash(2) });
	Records.Add({ CookOnly, Hash(3) });
	Records.Add({ NoMaps, GetNoShaderLibraryDescriptionHash() });
	Records.Add({ Carried, Hash(5) });
	Records.Add({ CarriedChanged, Hash(60) });
	Records.Add({ CarriedElsewhere, Hash(7) });
	Records.Add({ Failed, Hash(8) });
	Records.Add({ Unknown, Hash(9) });
	TMap<FString, TArray<FShaderLibraryMember>> Members;
	FString Error;
	if (!Test.TestTrue(TEXT("Members are selected from committed records"), SelectShaderLibraryMembers(State, Records, Base, Format, false, Members, Error)))
	{
		Test.AddError(Error);
		return false;
	}
	const TArray<FShaderLibraryMember>* Selected = Members.Find(Library);
	if (!Test.TestTrue(TEXT("One package library without plugins"), Members.Num() == 1 && Selected != nullptr))
	{
		return false;
	}
	{
		const FName MixedCase(TEXT("/Game/MemberSelectionMixedCase"));
		FZenShaderCookState::FTarget SpellingState;
		SpellingState.PackageReferences.Add(MixedCase, Reference(EPackageReferenceType::Stage, false));
		const FCommittedPackageRecord Record{ MixedCase, Hash(11) };
		TMap<FString, TArray<FShaderLibraryMember>> SpellingMembers;
		Test.TestTrue(TEXT("Member names are spelled as the op keys are"),
			SelectShaderLibraryMembers(SpellingState, MakeArrayView(&Record, 1), Base, Format, false, SpellingMembers, Error)
			&& SpellingMembers.Contains(Library)
			&& SpellingMembers.FindChecked(Library)[0].PackageName.ToString().Equals(TEXT("/game/memberselectionmixedcase"), ESearchCase::CaseSensitive));
	}
	TArray<FName> Names;
	for (const FShaderLibraryMember& Member : *Selected) { Names.Add(Member.PackageName); }
	Test.TestTrue(TEXT("Saved, reused, cook-only and carried packages are members, sorted by name; a package without shader maps, "
		"a failed one, an unknown one, a carried one whose description changed and one held by another library are not"),
		Names == TArray<FName>({ Carried, CookOnly, Reused, Saved }));
	Test.TestTrue(TEXT("A carried member is unreferenced and keeps its hash"), (*Selected)[0].Type == EPackageReferenceType::Unreferenced
		&& (*Selected)[0].DescriptionHash == Hash(5));

	// The inputs of a library change with a member's description, its reference type, its Stages and the chunk directory,
	// and with nothing else.
	TArray<FShaderLibraryStageMetadata> Stages;
	Stages.SetNum(2);
	Stages[0].Name = TEXT("ShaderArchive-Unchunked.ushaderbytecode");
	Stages[1].Name = TEXT("ShaderArchive-Chunk7.ushaderbytecode");
	Stages[1].ChunkId = 7;
	Stages[1].Packages.Add(CookOnly);
	const TArray<FString> Destinations = { TEXT("../../../A"), TEXT("../../../B") };
	const FString ChunkDirectory(TEXT("A"));
	const FIoHash Inputs = HashPackageLibraryInputs(Library, Format, 12, *Selected, Stages, Destinations, ChunkDirectory);
	Test.TestTrue(TEXT("Inputs are stable"), Inputs == HashPackageLibraryInputs(Library, Format, 12, *Selected, Stages, Destinations, ChunkDirectory));
	Test.TestTrue(TEXT("A changed chunk directory changes the inputs"),
		Inputs != HashPackageLibraryInputs(Library, Format, 12, *Selected, Stages, Destinations, TEXT("B")));
	TArray<FShaderLibraryMember> Changed = *Selected;
	Changed[1].DescriptionHash = Hash(33);
	Test.TestTrue(TEXT("A changed description changes the inputs"), Inputs != HashPackageLibraryInputs(Library, Format, 12, Changed, Stages, Destinations, ChunkDirectory));
	Changed = *Selected;
	Changed[1].Type = EPackageReferenceType::Stage;
	Test.TestTrue(TEXT("A changed reference type changes the inputs"), Inputs != HashPackageLibraryInputs(Library, Format, 12, Changed, Stages, Destinations, ChunkDirectory));
	TArray<FShaderLibraryStageMetadata> OtherStages = Stages;
	OtherStages[1].Packages.Add(Saved);
	Test.TestTrue(TEXT("A member entering a chunk changes the inputs"), Inputs != HashPackageLibraryInputs(Library, Format, 12, *Selected, OtherStages, Destinations, ChunkDirectory));
	OtherStages = Stages;
	OtherStages[1].Packages.Add(Unknown);
	Test.TestTrue(TEXT("A package of another library entering a chunk does not"), Inputs == HashPackageLibraryInputs(Library, Format, 12, *Selected, OtherStages, Destinations, ChunkDirectory));

	// Descriptions come from this cook's reuse decisions where one holds the committed hash; nothing else is read.
	for (const FShaderLibraryMember& Member : *Selected)
	{
		FZenShaderCookState::FTarget::FAvailableDescription& Available = State.AvailableDescriptions.Add(Member.PackageName);
		Available.Hash = Member.DescriptionHash;
		Available.Capture.PackageName = Member.PackageName;
	}
	FTestShaderLibraryOplog EmptyOplog;
	Test.TestTrue(TEXT("Available descriptions load without a read"), LoadMemberShaderDescriptions(State, EmptyOplog, *Selected, Error)
		&& State.CommittedDescriptions.Num() == Selected->Num() && State.AvailableDescriptions.IsEmpty());
	TArray<FShaderLibraryMember> NotAtHand;
	NotAtHand.Add({ Unknown, Hash(9), EPackageReferenceType::Stage });
	Test.TestFalse(TEXT("A description that is not at hand is read from the oplog, which does not hold it"),
		LoadMemberShaderDescriptions(State, EmptyOplog, NotAtHand, Error));
	FZenShaderCookState::FTarget::FAvailableDescription& Stale = State.AvailableDescriptions.Add(Unknown);
	Stale.Hash = Hash(90);
	Stale.Capture.PackageName = Unknown;
	Test.TestFalse(TEXT("An available description with another hash is not used"), LoadMemberShaderDescriptions(State, EmptyOplog, NotAtHand, Error));
	Test.TestTrue(TEXT("A refused description is not installed"), !State.CommittedDescriptions.Contains(Unknown));

	// What makes the selection fail.
	State.AcceptedPackageDescriptions.FindChecked(Saved) = Hash(100);
	Test.TestFalse(TEXT("A committed record that differs from the accepted save is refused"), SelectShaderLibraryMembers(State, Records, Base, Format, false, Members, Error));
	State.AcceptedPackageDescriptions.FindChecked(Saved) = Hash(1);
	Records.RemoveAll([&Saved](const FCommittedPackageRecord& Record) { return Record.PackageName == Saved; });
	Test.TestFalse(TEXT("A saved package without a committed record is refused"), SelectShaderLibraryMembers(State, Records, Base, Format, false, Members, Error));
	Records.Add({ Saved, Hash(1) });
	Published.Add(Reused, { Hash(2), Library });
	Records.RemoveAll([&Reused](const FCommittedPackageRecord& Record) { return Record.PackageName == Reused; });
	Test.TestFalse(TEXT("A referenced package the library held and that has no record now is refused"), SelectShaderLibraryMembers(State, Records, Base, Format, false, Members, Error));
	Records.Add({ Reused, Hash(1) });
	Test.TestFalse(TEXT("Two packages with one description are refused"), SelectShaderLibraryMembers(State, Records, Base, Format, false, Members, Error));
	Records.Last().DescriptionHash = Hash(2);
	Test.TestTrue(TEXT("The repaired records select again"), SelectShaderLibraryMembers(State, Records, Base, Format, false, Members, Error));
	return true;
}

static bool TestShaderPublicationInputs(FAutomationTestBase& Test)
{
	const FIoHash Metadata = FIoHash::HashBuffer("metadata", 8);
	FShaderHash A, B;
	A.Hash = 10;
	B.Hash = 20;
	TArray<FShaderHash> Maps{A, B};
	TArray<FString> Destinations{TEXT("../../../Project/Content/ShaderArchive-Test")};
	const FString ChunkDirectory(TEXT("Project/Content"));
	const FIoHash Baseline = UE::Cook::HashShaderPublicationInputs(Metadata, Maps, Destinations, ChunkDirectory);
	Maps = {B, A, A};
	Test.TestTrue(TEXT("Runtime map duplicates and order do not change publication inputs"),
		UE::Cook::HashShaderPublicationInputs(Metadata, Maps, Destinations, ChunkDirectory) == Baseline);
	Maps = {A};
	Test.TestTrue(TEXT("Runtime membership changes publication inputs"),
		UE::Cook::HashShaderPublicationInputs(Metadata, Maps, Destinations, ChunkDirectory) != Baseline);
	Maps = {A, B};
	Destinations[0] += TEXT("-moved");
	Test.TestTrue(TEXT("Destination changes publication inputs"),
		UE::Cook::HashShaderPublicationInputs(Metadata, Maps, Destinations, ChunkDirectory) != Baseline);
	Destinations[0].LeftChopInline(6);
	Test.TestTrue(TEXT("Chunk directory changes publication inputs"),
		UE::Cook::HashShaderPublicationInputs(Metadata, Maps, Destinations, TEXT("Other/Content")) != Baseline);
	Test.TestTrue(TEXT("Metadata changes publication inputs"),
		UE::Cook::HashShaderPublicationInputs(FIoHash::HashBuffer("other metadata", 14), Maps, Destinations, ChunkDirectory) != Baseline);
	return true;
}

static bool TestPublishedShaderLibraryInputs(FAutomationTestBase& Test)
{
	const TArray<FString> Keys{TEXT("ShaderLibrary-A"), TEXT("ShaderLibrary-B")};
	auto MakeResponse = [](const FString& Key, bool bRetired)
	{
		FCbWriter Writer;
		Writer.BeginObject();
		Writer.BeginObject("entry");
		Writer << "key" << Key;
		if (!bRetired)
		{
			Writer << "type" << "ShaderLibrary";
			Writer << "version" << uint32(1);
			Writer.AddBinaryAttachment("metadata", FIoHash::HashBuffer("metadata", 8));
			Writer.BeginObject("build");
			Writer << "recipe" << uint32(1);
			Writer << "inputs" << FIoHash::HashBuffer("inputs", 6);
			Writer.EndObject();
		}
		Writer.EndObject();
		Writer.EndObject();
		return Writer.Save().AsObject();
	};
	const FCbObject Live = MakeResponse(Keys[0], false);
	const FCbObject Retired = MakeResponse(Keys[1], true);
	TArray<TIoStatusOr<FCbObject>> Responses{Live, Retired};
	TArray<FCbObject> Ops;
	Test.TestTrue(TEXT("Complete responses resolve every requested format"),
		UE::Cook::TryGetPublishedShaderLibraryOps(Responses, Keys, Ops));
	Test.TestEqual(TEXT("Responses retain all requested formats"), Ops.Num(), Keys.Num());
	if (Ops.Num() == Keys.Num())
	{
		Test.TestTrue(TEXT("Live response retains complete publication metadata and fingerprints"),
			Ops[0].GetHash() == Live["entry"].AsObjectView().GetHash());
		Test.TestTrue(TEXT("Retirement is a present key-only record, not a failed lookup"),
			Ops[1].GetHash() == Retired["entry"].AsObjectView().GetHash());
	}
	Responses = {Live, Retired};
	Responses[1] = FIoStatus(EIoErrorCode::NotFound);
	Test.TestTrue(TEXT("Not found is an absent library, not a failed read"),
		UE::Cook::TryGetPublishedShaderLibraryOps(Responses, Keys, Ops));
	Test.TestTrue(TEXT("Absent library leaves its slot empty beside the live one"),
		Ops.Num() == Keys.Num() && Ops[0].GetHash() == Live["entry"].AsObjectView().GetHash() && !Ops[1]);
	for (int32 Failure = 0; Failure < 6; ++Failure)
	{
		Test.PushContext(FString::Printf(TEXT("FailedResponse%d"), Failure));
		Responses = {Live, Retired};
		switch (Failure)
		{
		case 0: Responses.RemoveAt(1); break;
		case 1: Responses[1] = FIoStatus(EIoErrorCode::HttpReadError); break;
		case 2:
		case 3:
		case 4:
			{
				FCbWriter Writer;
				Writer.BeginObject();
				// No entry, non-object entry, or object without a key.
				if (Failure == 3) { Writer << "entry" << uint32(1); }
				if (Failure == 4) { Writer.BeginObject("entry"); Writer.EndObject(); }
				Writer.EndObject();
				Responses[1] = Writer.Save().AsObject();
				break;
			}
		case 5: Responses[1] = MakeResponse(TEXT("ShaderLibrary-Other"), false); break;
		}
		Ops = {Live};
		Test.TestFalse(TEXT("A failed read does not resolve"),
			UE::Cook::TryGetPublishedShaderLibraryOps(Responses, Keys, Ops));
		Test.TestTrue(TEXT("No stale or partial response escapes a failed read"), Ops.IsEmpty());
		Test.PopContext();
	}
	// Presence is separate from validity: the common metadata parser must see malformed live records.
	FCbWriter Malformed;
	Malformed.BeginObject();
	Malformed.BeginObject("entry");
	Malformed << "key" << Keys[1];
	Malformed << "unexpected" << true;
	Malformed.EndObject();
	Malformed.EndObject();
	Responses = {Live, Malformed.Save().AsObject()};
	Test.TestTrue(TEXT("Malformed live op is passed to validation, not treated as absent"),
		UE::Cook::TryGetPublishedShaderLibraryOps(Responses, Keys, Ops));

	UE::Cook::FZenShaderCookState::FTarget State;
	TArray<FPackageStoreEntryResource> Entries;
	Entries.SetNum(2);
	Entries[0].PackageName = FName(TEXT("/Game/Producer"));
	Entries[0].ShaderMapHashes.AddDefaulted();
	Entries[1].PackageName = FName(TEXT("/Game/ShaderFree"));
	UE::Cook::CollectPublishedShaderPackagePresence(State, Entries);
	Test.TestEqual(TEXT("Only shader producers enter the presence set"), State.PackagesWithShaderMaps.Num(), 1);
	Test.TestTrue(TEXT("Producer identity comes from the writer entry"), State.PackagesWithShaderMaps.Contains(Entries[0].PackageName));
	Entries[0].ShaderMapHashes.Reset();
	UE::Cook::CollectPublishedShaderPackagePresence(State, Entries);
	Test.TestTrue(TEXT("Recollection clears old shader presence"), State.PackagesWithShaderMaps.IsEmpty());
	Entries[0].ShaderMapHashes.AddDefaulted();
	UE::Cook::CollectPublishedShaderPackagePresence(State, Entries);
	UE::Cook::CollectPublishedShaderPackagePresence(State, {});
	Test.TestTrue(TEXT("Empty writer leaves no shader presence"), State.PackagesWithShaderMaps.IsEmpty());

	const UTF8CHAR* DescriptionId = UE::FZenStoreHttpClient::FindOrAddAttachmentId(UE::Cook::ShaderLibraryDescriptionAttachmentKey);
	const UTF8CHAR* OtherId = UE::FZenStoreHttpClient::FindOrAddAttachmentId(UTF8TEXTVIEW("meta.other"));
	const FIoHash DescriptionHash = FIoHash::HashBuffer("description", 11);
	TArray<IPackageStoreWriter::FOplogCookInfo> CookInfos;
	CookInfos.SetNum(2);
	CookInfos[0].PackageName = FName(TEXT("/Game/Producer"));
	CookInfos[0].Attachments = {{OtherId, FIoHash::HashBuffer("other", 5)}, {DescriptionId, DescriptionHash}};
	CookInfos[1].PackageName = FName(TEXT("/Game/ShaderFree"));
	CookInfos[1].Attachments = {{OtherId, FIoHash::HashBuffer("other", 5)}};
	const TArray<UE::Cook::FCommittedPackageRecord> Collected = UE::Cook::CollectCommittedPackageRecords(CookInfos);
	Test.TestEqual(TEXT("Every committed package has a record"), Collected.Num(), CookInfos.Num());
	if (Collected.Num() == CookInfos.Num())
	{
		Test.TestTrue(TEXT("Description attachment is the committed identity, other attachments are not"),
			Collected[0].DescriptionHash == DescriptionHash);
		Test.TestTrue(TEXT("Package without the attachment commits the no-description identity"),
			Collected[1].DescriptionHash == UE::Cook::GetNoShaderLibraryDescriptionHash());
	}
	return true;
}

static bool TestPublishedGlobalLibraryOps(FAutomationTestBase& Test)
{
	const TArray<FName> Formats{FName(TEXT("FormatA")), FName(TEXT("FormatB"))};
	const TArray<FString> Keys{MakeZenShaderLibraryOpKey(TEXT("Global"), Formats[0]), MakeZenShaderLibraryOpKey(TEXT("Global"), Formats[1])};
	FTestShaderLibraryOplog Published;
	FString Error;
	for (FName Format : Formats)
	{
		FZenShaderLibraryOutput Output;
		Output.InputHash = FIoHash::HashBuffer("inputs", 6);
		Output.LibraryName = TEXT("Global");
		Output.FormatName = Format;
		Output.ChunkDirectory = TEXT("Project/Content");
		Output.ResourceHeaderSize = 1;
		FCbPackage Op;
		bool bUnchanged = false;
		if (!Test.TestTrue(TEXT("The fixture publishes Global"),
			BuildZenShaderLibraryOp(Output, nullptr, Op, bUnchanged, Error) && Published.AppendOp(MoveTemp(Op)).IsOk()))
		{
			return false;
		}
	}
	const FIoHash MetadataOfA = Published.Ops[Keys[0]]["metadata"].AsAttachment();
	UE::Cook::FZenShaderCookState::FTarget State;
	TArray<UE::Cook::FUnreadableShaderLibraryInput> Unreadable;
	auto ReadLeavesOnlyB = [&](FTestShaderLibraryOplog& Oplog, const TCHAR* Reason)
	{
		// Seeded so that the read has to drop an op that it no longer takes as published.
		State.PublishedOps.Add(Keys[0]);
		return UE::Cook::ReadPublishedGlobalLibraryOps(State, Oplog, Formats, Unreadable, Error)
			&& Unreadable.Num() == 1 && Unreadable[0].Key == Keys[0] && Unreadable[0].Reason.Contains(Reason)
			&& State.PublishedOps.Num() == 1 && State.PublishedOps.Contains(Keys[1])
			&& State.KeysPendingMetadataRepair.Num() == 1 && State.KeysPendingMetadataRepair.Contains(Keys[0]);
	};
	Test.TestTrue(TEXT("What was published reads back"),
		UE::Cook::ReadPublishedGlobalLibraryOps(State, Published, Formats, Unreadable, Error)
		&& Unreadable.IsEmpty() && State.PublishedOps.Num() == 2);
	{
		FTestShaderLibraryOplog Missing = Published;
		Missing.Attachments.Remove(MetadataOfA);
		Test.TestTrue(TEXT("An op whose metadata is gone is named and left out"), ReadLeavesOnlyB(Missing, TEXT("Cannot read published ShaderLibrary metadata")));
	}
	{
		FTestShaderLibraryOplog Damaged = Published;
		Damaged.Attachments[MetadataOfA] = FSharedBuffer::Clone("damaged", 7);
		Test.TestTrue(TEXT("An op whose metadata does not have its hash is named and left out"), ReadLeavesOnlyB(Damaged, TEXT("Hash mismatch for published ShaderLibrary metadata")));
	}
	{
		FTestShaderLibraryOplog Unloadable = Published;
		const FSharedBuffer Bytes = FSharedBuffer::Clone("unloadable", 10);
		FCbWriter Writer;
		Writer.BeginObject();
		for (FCbFieldView Field : Published.Ops[Keys[0]])
		{
			if (Field.GetName() == UTF8TEXTVIEW("metadata"))
			{
				Writer.AddBinaryAttachment("metadata", FIoHash::HashBuffer(Bytes));
			}
			else
			{
				Writer.AddField(Field.GetName(), Field);
			}
		}
		Writer.EndObject();
		Unloadable.Ops[Keys[0]] = Writer.Save().AsObject();
		Unloadable.Attachments.Add(FIoHash::HashBuffer(Bytes), Bytes);
		Test.TestTrue(TEXT("An op whose metadata does not load is named and left out"), ReadLeavesOnlyB(Unloadable, TEXT("Zen shader library")));
	}
	{
		FTestShaderLibraryOplog Other = Published;
		Other.Ops[Keys[0]] = Other.Ops[Keys[1]];
		Test.TestTrue(TEXT("An op whose metadata is of another format is named and left out"), ReadLeavesOnlyB(Other, TEXT("Published ShaderLibrary metadata identity mismatch")));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FShaderLibraryZenCookStateTest,
	"System.Editor.UnrealEd.Shaders.ZenCookState",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FShaderLibraryZenCookStateTest::RunTest(const FString& Parameters)
{
	bool bOk = true;
	PushContext(TEXT("PublishedInputs"));
	bOk &= TestPublishedShaderLibraryInputs(*this);
	PopContext();
	PushContext(TEXT("PublishedGlobalLibraryOps"));
	bOk &= TestPublishedGlobalLibraryOps(*this);
	PopContext();
	PushContext(TEXT("PublicationInputs"));
	bOk &= TestShaderPublicationInputs(*this);
	PopContext();
	PushContext(TEXT("ShaderCookDescription"));
	bOk &= TestShaderCookDescription(*this);
	PopContext();
	PushContext(TEXT("ShaderLibraryMemberSelection"));
	bOk &= TestShaderLibrarySaveAndCommitResults(*this);
	PopContext();
	PushContext(TEXT("ShaderDescriptionReuse"));
	bOk &= TestShaderDescriptionReuse(*this);
	PopContext();
	PushContext(TEXT("ShaderLibraryMemberSelection"));
	bOk &= TestShaderLibraryMemberSelection(*this);
	bOk &= TestPackageShaderLibraryNames(*this);
	PopContext();
	PushContext(TEXT("PackageLibraryPublication"));
	bOk &= TestPackageLibraryPublication(*this);
	PopContext();
	return bOk;
}

#endif // WITH_DEV_AUTOMATION_TESTS
