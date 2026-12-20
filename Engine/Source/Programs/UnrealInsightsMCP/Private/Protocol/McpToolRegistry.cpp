// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "McpToolRegistry.h"
#include "LiveTrace.h"

#include "McpTools.h"
#include "ObjectReferenceTools.h"
#include "TraceExport.h"
#include "TraceSession.h"

#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "GenericPlatform/GenericPlatformFile.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "JsonDomBuilder.h"
#include "Math/UnrealMathUtility.h"
#include "Misc/Char.h"
#include "Misc/Guid.h"
#include "Misc/Optional.h"
#include "Misc/PathViews.h"
#include "Misc/Paths.h"
#include "Policies/CondensedJsonPrintPolicy.h"
#include "Serialization/Archive.h"
#include "Templates/UniquePtr.h"

#include <limits>

namespace
{
	TSharedRef<FJsonObject> MakeStringProp(const FString& Description)
	{
		TSharedRef<FJsonObject> Prop = MakeShared<FJsonObject>();
		Prop->SetStringField(TEXT("type"), TEXT("string"));
		Prop->SetStringField(TEXT("description"), Description);
		return Prop;
	}

	TSharedRef<FJsonObject> MakeNumberProp(const FString& Description)
	{
		TSharedRef<FJsonObject> Prop = MakeShared<FJsonObject>();
		Prop->SetStringField(TEXT("type"), TEXT("number"));
		Prop->SetStringField(TEXT("description"), Description);
		return Prop;
	}

	TSharedRef<FJsonObject> MakeIntegerProp(const FString& Description)
	{
		TSharedRef<FJsonObject> Prop = MakeShared<FJsonObject>();
		Prop->SetStringField(TEXT("type"), TEXT("integer"));
		Prop->SetStringField(TEXT("description"), Description);
		return Prop;
	}

	TSharedRef<FJsonObject> MakeBoolProp(const FString& Description)
	{
		TSharedRef<FJsonObject> Prop = MakeShared<FJsonObject>();
		Prop->SetStringField(TEXT("type"), TEXT("boolean"));
		Prop->SetStringField(TEXT("description"), Description);
		return Prop;
	}

	TSharedRef<FJsonObject> MakeNumberArrayProp(const FString& Description)
	{
		TSharedRef<FJsonObject> Items = MakeShared<FJsonObject>();
		Items->SetStringField(TEXT("type"), TEXT("number"));

		TSharedRef<FJsonObject> Prop = MakeShared<FJsonObject>();
		Prop->SetStringField(TEXT("type"), TEXT("array"));
		Prop->SetStringField(TEXT("description"), Description);
		Prop->SetObjectField(TEXT("items"), Items);
		return Prop;
	}

	TSharedRef<FJsonObject> MakeStringArrayProp(const FString& Description)
	{
		TSharedRef<FJsonObject> Items = MakeShared<FJsonObject>();
		Items->SetStringField(TEXT("type"), TEXT("string"));

		TSharedRef<FJsonObject> Prop = MakeShared<FJsonObject>();
		Prop->SetStringField(TEXT("type"), TEXT("array"));
		Prop->SetStringField(TEXT("description"), Description);
		Prop->SetObjectField(TEXT("items"), Items);
		return Prop;
	}

	/** An object property with no declared properties. (McpMetaTools.cpp has a MakeObjectProp; both can share a unity file.) */
	TSharedRef<FJsonObject> MakeAnyObjectProp(const FString& Description)
	{
		TSharedRef<FJsonObject> Prop = MakeShared<FJsonObject>();
		Prop->SetStringField(TEXT("type"), TEXT("object"));
		Prop->SetStringField(TEXT("description"), Description);
		return Prop;
	}

	/** A string property with an `enum` constraint (values emitted in the given order). */
	TSharedRef<FJsonObject> MakeEnumStringProp(const FString& Description, const TArray<FString>& Values)
	{
		TSharedRef<FJsonObject> Prop = MakeShared<FJsonObject>();
		Prop->SetStringField(TEXT("type"), TEXT("string"));
		Prop->SetStringField(TEXT("description"), Description);

		TArray<TSharedPtr<FJsonValue>> EnumValues;
		EnumValues.Reserve(Values.Num());
		for (const FString& Value : Values)
		{
			EnumValues.Add(MakeShared<FJsonValueString>(Value));
		}
		Prop->SetArrayField(TEXT("enum"), EnumValues);
		return Prop;
	}

	TSharedRef<FJsonObject> MakeSchema(
		const TSharedRef<FJsonObject>& Properties,
		const TArray<TSharedPtr<FJsonValue>>& Required = TArray<TSharedPtr<FJsonValue>>())
	{
		TSharedRef<FJsonObject> Schema = MakeShared<FJsonObject>();
		Schema->SetStringField(TEXT("type"), TEXT("object"));
		Schema->SetObjectField(TEXT("properties"), Properties);
		if (Required.Num() > 0)
		{
			Schema->SetArrayField(TEXT("required"), Required);
		}
		return Schema;
	}

	/** Build a JSON string array for a schema's `required` field. */
	TArray<TSharedPtr<FJsonValue>> RequiredList(const TArray<FString>& Names)
	{
		TArray<TSharedPtr<FJsonValue>> Out;
		Out.Reserve(Names.Num());
		for (const FString& Name : Names)
		{
			Out.Add(MakeShared<FJsonValueString>(Name));
		}
		return Out;
	}

	/** The include_allocs / include_heaps / include_swaps options of the allocation-query tools. */
	void AddAllocKindProps(const TSharedRef<FJsonObject>& Props)
	{
		Props->SetObjectField(TEXT("include_allocs"), MakeBoolProp(TEXT("Count regular allocations. Default true.")));
		Props->SetObjectField(TEXT("include_heaps"), MakeBoolProp(TEXT("Count heap blocks (allocations marked as heaps, e.g. allocator pools and OS reservations). A heap block contains the allocations made inside it, so combining with include_allocs counts those bytes twice. Default false.")));
		Props->SetObjectField(TEXT("include_swaps"), MakeBoolProp(TEXT("Count swap entries (pages of allocations that were swapped out, on platforms with memory swap). Default false.")));
	}

	struct FAllocKindArgs
	{
		bool bIncludeAllocs = true;
		bool bIncludeHeaps = false;
		bool bIncludeSwaps = false;
	};

	// The first word of a trace stream, read as the analysis engine reads it: a native uint32, compared with the
	// multi-character constants spelt out. "TRCE" and "TRC2" start a header; the earliest traces had none and start
	// with their protocol and transport versions.
	constexpr uint32 MagicTRCE = (uint32('T') << 24) | (uint32('R') << 16) | (uint32('C') << 8) | uint32('E');
	constexpr uint32 MagicTRC2 = (uint32('T') << 24) | (uint32('R') << 16) | (uint32('C') << 8) | uint32('2');
	constexpr uint32 MagicEarly = 0x00000001; // protocol 0, transport 1

	bool IsTraceMagic(uint32 Magic)
	{
		return Magic == MagicTRCE || Magic == MagicTRC2 || Magic == MagicEarly;
	}

	/**
	 * Opens an export's output file, emptied, refusing a trace file there, which the export would overwrite: the loaded
	 * trace under any spelling of its path included. The file is opened for reading too and not truncated, and its first
	 * word is read through that handle: the check sees the file the export writes, whatever path or link names it, and
	 * only a file that is no trace is emptied. A file that cannot be read is refused, as it could be a trace. The errors
	 * are invalid params naming ArgName; the export writes through OutFile, so the validated file is the one used.
	 */
	TOptional<FMcpToolResult> OpenExportOutputFile(const FString& Path, const TCHAR* ArgName, TUniquePtr<IFileHandle>& OutFile)
	{
		// A NUL would end the name that the file system sees before the one given here.
		for (const TCHAR Char : Path)
		{
			if (Char < TEXT(' ') || Char == TEXT('\x7F'))
			{
				return FMcpToolResult::MakeProtocolError(-32602, FString::Printf(TEXT("Invalid params: %s must not contain control characters"), ArgName));
			}
		}
		TUniquePtr<IFileHandle> File(IPlatformFile::GetPlatformPhysical().OpenWrite(*Path, /*bAppend*/ true, /*bAllowRead*/ true));
		if (!File.IsValid())
		{
			return FMcpToolResult::MakeProtocolError(-32602, FString::Printf(TEXT("Invalid params: %s cannot be created or written: %s"), ArgName, *Path));
		}
		uint32 Magic = 0;
		if (File->Size() >= static_cast<int64>(sizeof(Magic)))
		{
			if (!File->Seek(0) || !File->Read(reinterpret_cast<uint8*>(&Magic), sizeof(Magic)))
			{
				return FMcpToolResult::MakeProtocolError(-32602,
					FString::Printf(TEXT("Invalid params: %s cannot be read, so it could be a trace file, which the export would overwrite: %s"), ArgName, *Path));
			}
			if (IsTraceMagic(Magic))
			{
				return FMcpToolResult::MakeProtocolError(-32602,
					FString::Printf(TEXT("Invalid params: %s is a trace file, which the export would overwrite: %s"), ArgName, *Path));
			}
		}
		if (!File->Truncate(0) || !File->Seek(0))
		{
			return FMcpToolResult::MakeProtocolError(-32602, FString::Printf(TEXT("Invalid params: %s cannot be created or written: %s"), ArgName, *Path));
		}
		OutFile = MoveTemp(File);
		return TOptional<FMcpToolResult>();
	}

	/**
	 * Whether the file starts like a trace stream: one of the magic words the analysis engine accepts ("TRCE",
	 * "TRC2", or the bare protocol/transport word of the earliest traces, which had no header), and holds more than
	 * the header. trace_open checks it before any trace is freed for the file, since a file that is not a trace, or a
	 * trace cut short before its first event, would load as an empty session. OutError says what is wrong with the file.
	 */
	bool IsTraceFile(const FString& FilePath, FString& OutError)
	{
		const TUniquePtr<FArchive> Reader(IFileManager::Get().CreateFileReader(*FilePath));
		if (!Reader.IsValid())
		{
			OutError = IFileManager::Get().FileExists(*FilePath)
				? FString::Printf(TEXT("Cannot read trace file: %s"), *FilePath)
				: FString::Printf(TEXT("Trace file not found: %s"), *FilePath);
			return false;
		}
		uint32 Magic = 0;
		if (Reader->TotalSize() < static_cast<int64>(sizeof(Magic)))
		{
			OutError = FString::Printf(TEXT("Not a trace file (empty or too short): %s"), *FilePath);
			return false;
		}
		Reader->Serialize(&Magic, sizeof(Magic));
		if (!IsTraceMagic(Magic))
		{
			OutError = FString::Printf(TEXT("Not a trace file (no trace header): %s"), *FilePath);
			return false;
		}

		// The header after the magic, as the analysis engine reads it: "TRC2" has a 16-bit metadata size and the
		// metadata, then the transport and protocol versions, a byte each; "TRCE" has only the two versions; the
		// earliest traces have none. The events follow it.
		int64 HeaderBytes = sizeof(Magic);
		if (Magic == MagicTRC2)
		{
			uint16 MetadataSize = 0;
			if (Reader->TotalSize() >= static_cast<int64>(sizeof(Magic) + sizeof(MetadataSize)))
			{
				Reader->Serialize(&MetadataSize, sizeof(MetadataSize));
			}
			HeaderBytes += sizeof(MetadataSize) + MetadataSize + 2;
		}
		else if (Magic == MagicTRCE)
		{
			HeaderBytes += 2;
		}
		if (Reader->TotalSize() <= HeaderBytes)
		{
			OutError = FString::Printf(TEXT("Not a trace file (it ends %s its trace header, before any event): %s"),
				Reader->TotalSize() < HeaderBytes ? TEXT("inside") : TEXT("with"), *FilePath);
			return false;
		}
		return true;
	}

	/**
	 * Shared "no trace loaded" tool error; the exact text is parity-tested. When the conversation has no
	 * current trace while its workspace has several loaded, the error names them instead (NoSessionHint).
	 */
	FMcpToolResult NoTraceLoaded(const FMcpToolContext& Context)
	{
		if (!Context.NoSessionHint.IsEmpty())
		{
			return FMcpToolResult::MakeResult(FJsonDomBuilder::FObject().Set(TEXT("error"), Context.NoSessionHint).ToString<TCondensedJsonPrintPolicy>(), true);
		}
		return FMcpToolResult::MakeResult(TEXT("{\"error\":\"No trace loaded. Use trace_open first.\"}"), true);
	}

	/**
	 * Reads hitch_threshold_ms into OutMs when the call gives it; false when the value is not a finite number above 0
	 * (at 0 or below every frame would be a hitch, and at infinity, which the engine's reader makes of inf or of a
	 * number past the double range, none would, so the value is a mistake, never a request).
	 */
	bool ReadHitchThreshold(const TSharedRef<FJsonObject>& Args, double& OutMs)
	{
		const TSharedPtr<FJsonValue> Value = Args->TryGetField(TEXT("hitch_threshold_ms"));
		if (!Value.IsValid())
		{
			return true;
		}
		double Ms = 0.0;
		if (Value->Type != EJson::Number || !Value->TryGetNumber(Ms) || !FMath::IsFinite(Ms) || !(Ms > 0.0))
		{
			return false;
		}
		OutMs = Ms;
		return true;
	}

	FMcpToolResult InvalidHitchThreshold()
	{
		return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: hitch_threshold_ms must be a finite number greater than 0"));
	}

	/** Whether the value names a log verbosity the log tools accept (case-insensitive); an unknown one would silently become Log. */
	bool IsLogVerbosity(const FString& Value)
	{
		static const TCHAR* const Names[] = { TEXT("fatal"), TEXT("error"), TEXT("warning"), TEXT("display"), TEXT("log"), TEXT("verbose"), TEXT("veryverbose") };
		for (const TCHAR* Name : Names)
		{
			if (Value.Equals(Name, ESearchCase::IgnoreCase))
			{
				return true;
			}
		}
		return false;
	}

	FMcpToolResult InvalidLogVerbosity()
	{
		return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: min_verbosity must be one of fatal, error, warning, display, log, verbose, veryverbose"));
	}

	/** How an argument read went: not given, a valid value, or given but not of the type the tool takes. */
	enum class EArgRead { Absent, Valid, Invalid };

	/**
	 * Reads an integer argument value by JSON type. The engine's accessors would round a fraction, read a number out of
	 * a string and fail silently on a null or a value past the int32 range, so this is what makes a wrong value an
	 * error instead of a default.
	 */
	EArgRead ReadIntValue(const TSharedPtr<FJsonValue>& Value, int32& OutValue)
	{
		if (!Value.IsValid())
		{
			return EArgRead::Absent;
		}
		double Number = 0.0;
		if (Value->Type != EJson::Number || !Value->TryGetNumber(Number) ||
			!FMath::IsFinite(Number) ||
			Number != FMath::FloorToDouble(Number) ||
			Number < static_cast<double>(std::numeric_limits<int32>::min()) ||
			Number > static_cast<double>(std::numeric_limits<int32>::max()))
		{
			return EArgRead::Invalid;
		}
		OutValue = static_cast<int32>(Number);
		return EArgRead::Valid;
	}

	/** The longest a live tool waits for answers, in seconds. */
	constexpr double LiveMaxWaitSeconds = 30.0;

	/** Reads a live tool's wait_s by JSON type: a finite number of seconds, from 0 to LiveMaxWaitSeconds. */
	EArgRead ReadWaitSeconds(const TSharedPtr<FJsonValue>& Value, double& OutSeconds)
	{
		if (!Value.IsValid())
		{
			return EArgRead::Absent;
		}
		double Seconds = 0.0;
		if (Value->Type != EJson::Number || !Value->TryGetNumber(Seconds) ||
			!FMath::IsFinite(Seconds) ||
			Seconds < 0.0 || Seconds > LiveMaxWaitSeconds)
		{
			return EArgRead::Invalid;
		}
		OutSeconds = Seconds;
		return EArgRead::Valid;
	}

	/** Reads an instance id by JSON type: a string that is a non-zero GUID, the id a process has on MessageBus. */
	EArgRead ReadInstanceId(const TSharedPtr<FJsonValue>& Value, FString& OutInstanceId)
	{
		if (!Value.IsValid())
		{
			return EArgRead::Absent;
		}
		FString Text;
		FGuid Guid;
		if (Value->Type != EJson::String || !Value->TryGetString(Text) ||
			!FGuid::Parse(Text, Guid) || !Guid.IsValid())
		{
			return EArgRead::Invalid;
		}
		OutInstanceId = Text;
		return EArgRead::Valid;
	}

	/** Reads a string argument value by JSON type: a non-empty string. */
	EArgRead ReadNonEmptyString(const TSharedPtr<FJsonValue>& Value, FString& OutText)
	{
		if (!Value.IsValid())
		{
			return EArgRead::Absent;
		}
		FString Text;
		if (Value->Type != EJson::String || !Value->TryGetString(Text) || Text.IsEmpty())
		{
			return EArgRead::Invalid;
		}
		OutText = Text;
		return EArgRead::Valid;
	}

	/** Whether the .. segments of a relative path lead out of the folder that it is relative to. */
	bool LeadsOutOfFolder(FStringView Path)
	{
		int32 Depth = 0;
		while (!Path.IsEmpty())
		{
			int32 SeparatorIndex = INDEX_NONE;
			for (int32 Index = 0; Index < Path.Len() && SeparatorIndex == INDEX_NONE; ++Index)
			{
				SeparatorIndex = (Path[Index] == TEXT('/') || Path[Index] == TEXT('\\')) ? Index : INDEX_NONE;
			}
			const FStringView Segment = SeparatorIndex == INDEX_NONE ? Path : Path.Left(SeparatorIndex);
			Path = SeparatorIndex == INDEX_NONE ? FStringView() : Path.RightChop(SeparatorIndex + 1);
			if (Segment == TEXT(".."))
			{
				if (--Depth < 0)
				{
					return true;
				}
			}
			else if (!Segment.IsEmpty() && Segment != TEXT("."))
			{
				++Depth;
			}
		}
		return false;
	}

	/** Reads a boolean argument value by JSON type: a number or a string is Invalid, not true. */
	EArgRead ReadBoolValue(const TSharedPtr<FJsonValue>& Value, bool& bOutValue)
	{
		if (!Value.IsValid())
		{
			return EArgRead::Absent;
		}
		return Value->Type == EJson::Boolean && Value->TryGetBool(bOutValue) ? EArgRead::Valid : EArgRead::Invalid;
	}

	/**
	 * Reads a list of trace channel or preset names by JSON type: an array of non-empty strings without commas, at which
	 * the runtime splits a channel list, or spaces, which no channel or preset name has.
	 */
	EArgRead ReadChannelNames(const TSharedPtr<FJsonValue>& Value, TArray<FString>& OutNames)
	{
		if (!Value.IsValid())
		{
			return EArgRead::Absent;
		}
		if (Value->Type != EJson::Array)
		{
			return EArgRead::Invalid;
		}
		TArray<FString> Names;
		for (const TSharedPtr<FJsonValue>& Item : Value->AsArray())
		{
			FString Name;
			if (!Item.IsValid() || Item->Type != EJson::String || !Item->TryGetString(Name) ||
				Name.IsEmpty() || Name.Contains(TEXT(",")) || Name.Contains(TEXT(" ")))
			{
				return EArgRead::Invalid;
			}
			Names.Add(Name);
		}
		OutNames = MoveTemp(Names);
		return EArgRead::Valid;
	}

	/**
	 * Reads instance_id or wait_s, which every trace-live control tool takes: true when Key names one of them, with
	 * OutInvalid set when its value is not of the right type.
	 */
	bool ReadLiveControlArg(FStringView Key, const TSharedPtr<FJsonValue>& Value, FString& OutInstanceId, double& OutWaitSeconds, FString& OutInvalid)
	{
		if (Key.Equals(TEXT("instance_id"), ESearchCase::IgnoreCase))
		{
			if (ReadInstanceId(Value, OutInstanceId) != EArgRead::Valid)
			{
				OutInvalid = TEXT("Invalid params: instance_id must be an instance id (a non-zero GUID)");
			}
			return true;
		}
		if (Key.Equals(TEXT("wait_s"), ESearchCase::IgnoreCase))
		{
			// A control tool needs at least one round of replies, which cannot arrive within no time.
			if (ReadWaitSeconds(Value, OutWaitSeconds) != EArgRead::Valid || OutWaitSeconds <= 0.0)
			{
				OutInvalid = TEXT("Invalid params: wait_s must be a number of seconds above 0, up to 30");
			}
			return true;
		}
		return false;
	}

	/** Reads auto_open's open_options: an object of trace_open's options, without file_path. Empty, or the error. */
	FString ReadOpenOptions(const TSharedPtr<FJsonValue>& Value, TSharedPtr<FJsonObject>& OutOptions)
	{
		if (!Value.IsValid() || Value->Type != EJson::Object || !Value->AsObject().IsValid())
		{
			return TEXT("Invalid params: open_options must be an object of trace_open's options");
		}
		OutOptions = Value->AsObject();
		if (OutOptions->HasField(TEXT("file_path")))
		{
			return TEXT("Invalid params: open_options takes trace_open's options, not file_path");
		}
		return FString();
	}

	/**
	 * Checks a trace file's path (trace_start's and trace_snapshot's): a file, with a name before its extension, and no
	 * control character. A folder would get a name the target makes up, and a name that is only an extension (".utrace")
	 * leaves no name to compare: no check could tell either from another trace. Empty, or the error.
	 */
	FString CheckTraceFilePath(const FString& Path)
	{
		const FStringView FileName = FPathViews::GetCleanFilename(Path);
		if (FileName.IsEmpty() || FileName == TEXT(".") || FileName == TEXT(".."))
		{
			return TEXT("Invalid params: path must name a file, not a folder");
		}
		// A NUL would end the name that the file system sees before the one checked here.
		for (const TCHAR Char : Path)
		{
			if (Char < TEXT(' ') || Char == TEXT('\x7F'))
			{
				return TEXT("Invalid params: path must not contain control characters");
			}
		}
		if (FPathViews::GetBaseFilename(Path).IsEmpty())
		{
			return TEXT("Invalid params: path must name a file with a name before its extension");
		}
		return FString();
	}

	/**
	 * Puts a path on this computer (the recorder's, trace_snapshot's) the way it will be used, with forward slashes as UE's
	 * paths take it on every platform (not FPaths::NormalizeFilename, which expands a leading ~ on Linux and Mac), and
	 * checks it: on Windows a path with a drive goes on from its root, and a relative path stays in the Recordings folder.
	 * Context names the call in the error. Empty, or the error.
	 */
	FString CheckRecordingsPath(FString& InOutPath, const TCHAR* Context)
	{
		InOutPath.ReplaceInline(TEXT("\\"), TEXT("/"));
#if PLATFORM_WINDOWS
		// "C:name" names a file in the current folder of drive C: neither under Recordings nor a full path.
		if (InOutPath.Len() >= 2 && InOutPath[1] == TEXT(':') && (InOutPath.Len() == 2 || InOutPath[2] != TEXT('/')))
		{
			return FString::Printf(TEXT("Invalid params: %s, a path with a drive must go on from its root (C:\\...)"), Context);
		}
#endif
		if (!InOutPath.IsEmpty() && UE::InsightsMCP::LiveTrace::IsRelativePath(InOutPath) && LeadsOutOfFolder(InOutPath))
		{
			return FString::Printf(TEXT("Invalid params: %s, a relative path stays in the Recordings folder; its .. cannot lead out of it"), Context);
		}
		return FString();
	}

	/**
	 * Checks auto_open's open_options (trace_stop's and trace_snapshot's) against trace_open's schema, since trace_open
	 * reads its options leniently (it ignores an unknown or mistyped one) and the live command goes out before it runs.
	 * Empty, or the error.
	 */
	FString CheckOpenOptions(const FMcpToolRegistry& Registry, const FJsonObject& OpenOptions)
	{
		const TSharedRef<FJsonObject> OpenSchema = Registry.FindByName(FName("trace_open"))->GetInputJsonSchema();
		const TSharedPtr<FJsonObject>* OpenProperties = nullptr;
		OpenSchema->TryGetObjectField(TEXT("properties"), OpenProperties);
		for (const TPair<FJsonObject::FStringType, TSharedPtr<FJsonValue>>& Option : OpenOptions.Values)
		{
			const TSharedPtr<FJsonObject>* OptionSchema = nullptr;
			if (OpenProperties == nullptr || !(*OpenProperties)->TryGetObjectField(Option.Key, OptionSchema))
			{
				TArray<FString> Names;
				if (OpenProperties != nullptr)
				{
					for (const TPair<FJsonObject::FStringType, TSharedPtr<FJsonValue>>& Property : (*OpenProperties)->Values)
					{
						if (!MakeStringView(Property.Key).Equals(TEXT("file_path"), ESearchCase::IgnoreCase))
						{
							Names.Add(FString(Property.Key));
						}
					}
				}
				return FString::Printf(TEXT("Invalid params: open_options has no option '%s'; trace_open takes %s"),
					*FString(Option.Key), *FString::Join(Names, TEXT(", ")));
			}
			FString Type;
			(*OptionSchema)->TryGetStringField(TEXT("type"), Type);
			const EJson Expected = Type == TEXT("boolean") ? EJson::Boolean
				: Type == TEXT("string") ? EJson::String
				: (Type == TEXT("number") || Type == TEXT("integer")) ? EJson::Number : EJson::None;
			if (Expected != EJson::None && (!Option.Value.IsValid() || Option.Value->Type != Expected))
			{
				return FString::Printf(TEXT("Invalid params: open_options.%s must be of type %s"), *FString(Option.Key), *Type);
			}
		}
		return FString();
	}

	/**
	 * auto_open's loader: trace_open itself, with the call's context, so that it adds the session for this conversation,
	 * as a direct trace_open would.
	 */
	TFunction<bool(const FString& FilePath, FString& OutResult)> MakeTraceOpener(const FMcpToolRegistry& Registry, FMcpToolContext& Context,
		const TSharedPtr<FJsonObject>& OpenOptions)
	{
		return [&Registry, &Context, OpenOptions](const FString& FilePath, FString& OutResult)
		{
			TSharedRef<FJsonObject> OpenArgs = MakeShared<FJsonObject>();
			if (OpenOptions.IsValid())
			{
				OpenArgs->Values = OpenOptions->Values;
			}
			OpenArgs->SetStringField(TEXT("file_path"), FilePath);
			const FMcpToolResult Opened = Registry.FindByName(FName("trace_open"))->Run(Context, OpenArgs);
			OutResult = Opened.Text;
			return !Opened.bProtocolError && !Opened.bToolError;
		};
	}

	/**
	 * Reads start_time or end_time, which the trace-gpu tools with a time window take: true when Key names one of them,
	 * with OutInvalid set when its value is not a finite number or is out of range.
	 */
	bool ReadGpuWindowArg(FStringView Key, const TSharedPtr<FJsonValue>& Value, double& OutStartTime, double& OutEndTime, FString& OutInvalid)
	{
		auto ReadTime = [&Key, &Value, &OutInvalid](const TCHAR* Name, double& OutTime)
		{
			if (!Key.Equals(Name, ESearchCase::IgnoreCase))
			{
				return false;
			}
			if (!Value.IsValid() || Value->Type != EJson::Number || !Value->TryGetNumber(OutTime) || !FMath::IsFinite(OutTime))
			{
				OutInvalid = FString::Printf(TEXT("Invalid params: %s must be a finite number"), Name);
			}
			// trace_gpu_queues gives the window in milliseconds rounded to 2 decimals (x 100), which must not overflow.
			else if (!FMath::IsFinite(OutTime * 100000.0))
			{
				OutInvalid = FString::Printf(TEXT("Invalid params: %s is out of range"), Name);
			}
			return true;
		};
		return ReadTime(TEXT("start_time"), OutStartTime) || ReadTime(TEXT("end_time"), OutEndTime);
	}

	/** Reads queue, which the GPU pass tools take: true when Key names it, with OutInvalid set when it is not a non-empty string. */
	bool ReadGpuQueueArg(FStringView Key, const TSharedPtr<FJsonValue>& Value, FString& OutQueue, FString& OutInvalid)
	{
		if (!Key.Equals(TEXT("queue"), ESearchCase::IgnoreCase))
		{
			return false;
		}
		if (ReadNonEmptyString(Value, OutQueue) != EArgRead::Valid)
		{
			OutInvalid = TEXT("Invalid params: queue must be a non-empty string");
		}
		return true;
	}

	/**
	 * Reads pass, which trace_gpu_pass_breakdown takes: true when Key names it, with OutInvalid set when it is not an
	 * array of 1 to GpuDefaults::MaxPassNames non-empty strings. A name given twice is kept once.
	 */
	bool ReadGpuPassNamesArg(FStringView Key, const TSharedPtr<FJsonValue>& Value, TArray<FString>& OutNames, FString& OutInvalid)
	{
		if (!Key.Equals(TEXT("pass"), ESearchCase::IgnoreCase))
		{
			return false;
		}

		const TCHAR* const InvalidText = TEXT("Invalid params: pass must be an array of 1 to 20 non-empty strings");
		if (!Value.IsValid() || Value->Type != EJson::Array)
		{
			OutInvalid = InvalidText;
			return true;
		}
		const TArray<TSharedPtr<FJsonValue>>& Items = Value->AsArray();
		if (Items.IsEmpty() || Items.Num() > UE::InsightsMCP::GpuDefaults::MaxPassNames)
		{
			OutInvalid = InvalidText;
			return true;
		}

		for (const TSharedPtr<FJsonValue>& Item : Items)
		{
			FString Name;
			if (ReadNonEmptyString(Item, Name) != EArgRead::Valid)
			{
				OutInvalid = InvalidText;
				return true;
			}
			if (!OutNames.ContainsByPredicate([&Name](const FString& Other) { return Other.Equals(Name, ESearchCase::CaseSensitive); }))
			{
				OutNames.Add(MoveTemp(Name));
			}
		}
		return true;
	}

	/** A GPU pass tool answer as a tool result. */
	FMcpToolResult MakeGpuPassResult(const McpTools::FGpuPassResult& Result)
	{
		return FMcpToolResult::MakeResult(Result.Text, Result.bIsError);
	}

	/**
	 * Reads budget_ms, which the trace-gpu frame tools take: true when Key names it, with OutInvalid set when its value is
	 * not a finite number greater than 0, else bOutBudgetGiven set.
	 */
	bool ReadGpuBudgetArg(FStringView Key, const TSharedPtr<FJsonValue>& Value, double& OutBudgetMs, bool& bOutBudgetGiven, FString& OutInvalid)
	{
		if (!Key.Equals(TEXT("budget_ms"), ESearchCase::IgnoreCase))
		{
			return false;
		}
		if (!Value.IsValid() || Value->Type != EJson::Number || !Value->TryGetNumber(OutBudgetMs) || !FMath::IsFinite(OutBudgetMs) || !(OutBudgetMs > 0.0))
		{
			OutInvalid = TEXT("Invalid params: budget_ms must be a finite number greater than 0");
		}
		else
		{
			bOutBudgetGiven = true;
		}
		return true;
	}

	/** Reads the integer argument Name: ReadIntValue on its value. */
	EArgRead ReadIntArg(const TSharedRef<FJsonObject>& Args, const TCHAR* Name, int32& OutValue)
	{
		return ReadIntValue(Args->TryGetField(Name), OutValue);
	}

	/** Reads a string argument value by JSON type: a null, number, array or object is Invalid, not the default. */
	EArgRead ReadStringValue(const TSharedPtr<FJsonValue>& Value, FString& OutValue)
	{
		if (!Value.IsValid())
		{
			return EArgRead::Absent;
		}
		return Value->Type == EJson::String && Value->TryGetString(OutValue) ? EArgRead::Valid : EArgRead::Invalid;
	}

	/** Reads the string argument Name: ReadStringValue on its value. */
	EArgRead ReadStringArg(const TSharedRef<FJsonObject>& Args, const TCHAR* Name, FString& OutValue)
	{
		return ReadStringValue(Args->TryGetField(Name), OutValue);
	}

	/**
	 * Reads a number argument value by JSON type: a finite number. The engine's reader makes infinity of inf and of a
	 * number past the double range, and NaN of nan, which no tool takes for a time, a size or a count.
	 */
	EArgRead ReadNumberValue(const TSharedPtr<FJsonValue>& Value, double& OutValue)
	{
		if (!Value.IsValid())
		{
			return EArgRead::Absent;
		}
		double Number = 0.0;
		if (Value->Type != EJson::Number || !Value->TryGetNumber(Number) || !FMath::IsFinite(Number))
		{
			return EArgRead::Invalid;
		}
		OutValue = Number;
		return EArgRead::Valid;
	}

	/**
	 * The typed reader of a tool's arguments. The engine's accessors (TryGetNumberField and the like) read a number out of
	 * a string ("ten" as 0, "7" as 7), true out of "yes" or 1, round -0.4 to 0, and take a null or an integer past the
	 * int32 range as not given, so a wrong argument silently became the default. This reads each argument by its JSON
	 * type: a value of another type, a null, an integer argument with a fraction or past the int32 range, or a number
	 * that is not finite is an error. A handler reads all its arguments first and returns Error() when HasError(), before
	 * its session guard, so that a malformed call is a protocol error whether or not a trace is loaded. Argument names
	 * match in any case, as the JSON object's own lookup does.
	 */
	class FToolArgs
	{
	public:
		explicit FToolArgs(const TSharedRef<FJsonObject>& InArgs)
			: Args(InArgs)
		{
		}

		/** Whether the call gives the argument, with any value. */
		bool Has(const TCHAR* Name) const
		{
			return Args->HasField(Name);
		}

		/** Each reader sets the value and returns true when the argument is given and of its type. */
		bool Int(const TCHAR* Name, int32& OutValue)
		{
			return Check(Name, ReadIntValue(Args->TryGetField(Name), OutValue), TEXT("an integer"));
		}

		bool Number(const TCHAR* Name, double& OutValue)
		{
			return Check(Name, ReadNumberValue(Args->TryGetField(Name), OutValue), TEXT("a finite number"));
		}

		bool String(const TCHAR* Name, FString& OutValue)
		{
			return Check(Name, ReadStringArg(Args, Name, OutValue), TEXT("a string"));
		}

		bool Bool(const TCHAR* Name, bool& bOutValue)
		{
			return Check(Name, ReadBoolValue(Args->TryGetField(Name), bOutValue), TEXT("true or false"));
		}

		/** An array of finite numbers. */
		bool NumberArray(const TCHAR* Name, TArray<double>& OutValues)
		{
			const TSharedPtr<FJsonValue> Value = Args->TryGetField(Name);
			if (!Value.IsValid())
			{
				return false;
			}
			TArray<double> Values;
			bool bValid = Value->Type == EJson::Array;
			if (bValid)
			{
				for (const TSharedPtr<FJsonValue>& Item : Value->AsArray())
				{
					double Number = 0.0;
					bValid = bValid && ReadNumberValue(Item, Number) == EArgRead::Valid;
					Values.Add(Number);
				}
			}
			if (bValid)
			{
				OutValues = MoveTemp(Values);
			}
			return Check(Name, bValid ? EArgRead::Valid : EArgRead::Invalid, TEXT("an array of finite numbers"));
		}

		/** A handler's own check of a value of the right type, kept unless an earlier argument failed. */
		void Fail(const FString& InMessage)
		{
			if (Message.IsEmpty())
			{
				Message = InMessage;
			}
		}

		bool HasError() const
		{
			return !Message.IsEmpty();
		}

		/** The first argument that failed, as a -32602 error. */
		FMcpToolResult Error() const
		{
			return FMcpToolResult::MakeProtocolError(-32602, Message);
		}

	private:
		bool Check(const TCHAR* Name, EArgRead Read, const TCHAR* Expected)
		{
			if (Read == EArgRead::Invalid)
			{
				Fail(FString::Printf(TEXT("Invalid params: %s must be %s"), Name, Expected));
			}
			return Read == EArgRead::Valid;
		}

		TSharedRef<FJsonObject> Args;
		FString Message;
	};

	/** The include_allocs / include_heaps / include_swaps options of the allocation-query tools. */
	FAllocKindArgs ReadAllocKindArgs(FToolArgs& Reader)
	{
		FAllocKindArgs Out;
		Reader.Bool(TEXT("include_allocs"), Out.bIncludeAllocs);
		Reader.Bool(TEXT("include_heaps"), Out.bIncludeHeaps);
		Reader.Bool(TEXT("include_swaps"), Out.bIncludeSwaps);
		return Out;
	}

	/**
	 * Reads frame_type into OutFrameType as "game" (the default when absent) or "render", whatever the caller's case;
	 * false for any other value. Before, any other value silently selected the game frames while the result and the
	 * out-of-range message echoed it.
	 */
	bool ReadFrameType(const TSharedRef<FJsonObject>& Args, FString& OutFrameType)
	{
		FString Value;
		const EArgRead Read = ReadStringArg(Args, TEXT("frame_type"), Value);
		if (Read == EArgRead::Absent)
		{
			OutFrameType = TEXT("game");
			return true;
		}
		if (Read == EArgRead::Invalid ||
			!(Value.Equals(TEXT("game"), ESearchCase::IgnoreCase) ||
			  Value.Equals(TEXT("render"), ESearchCase::IgnoreCase)))
		{
			return false;
		}
		OutFrameType = Value.ToLower();
		return true;
	}

	FMcpToolResult InvalidFrameType()
	{
		return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: frame_type must be game or render"));
	}

	/** The thread argument of the frame tools (FInsightsTraceSession::SelectThreads). */
	TSharedRef<FJsonObject> MakeThreadProp()
	{
		return MakeStringProp(TEXT("Whose timers are ranked: a thread name as the trace has it, ignoring case (e.g. GameThread, RenderThread 0; Thread_<id> for a thread the trace does not name), or all for every thread, where idle waits of worker threads come first. Default: GameThread for game frames, the render thread for render frames."));
	}

	/** Reads the thread argument: empty when absent (the frame type's own thread); false unless a non-empty string. */
	bool ReadThreadArg(const TSharedRef<FJsonObject>& Args, FString& OutThread)
	{
		const EArgRead Read = ReadStringArg(Args, TEXT("thread"), OutThread);
		OutThread.TrimStartAndEndInline();
		return Read == EArgRead::Absent || (Read == EArgRead::Valid && !OutThread.IsEmpty());
	}

	FMcpToolResult InvalidThread()
	{
		return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: thread must be a thread name or all"));
	}

	/** The session_id argument the registry adds to every tool but trace_open and trace_sessions. */
	TSharedRef<FJsonObject> MakeSessionIdProp()
	{
		return MakeStringProp(TEXT("The loaded trace to work on: a session_id from trace_open or trace_sessions. Default: this conversation's current trace (its last trace_open), else the only trace loaded for this workspace."));
	}

	/** Arguments without session_id, for the handler: the closed-parameter tools reject arguments they don't know. */
	TSharedRef<FJsonObject> WithoutSessionId(const TSharedRef<FJsonObject>& Args)
	{
		TSharedRef<FJsonObject> Rest = MakeShared<FJsonObject>();
		for (const TPair<FJsonObject::FStringType, TSharedPtr<FJsonValue>>& Arg : Args->Values)
		{
			if (!MakeStringView(Arg.Key).Equals(TEXT("session_id"), ESearchCase::CaseSensitive))
			{
				Rest->SetField(Arg.Key, Arg.Value);
			}
		}
		return Rest;
	}
}

FMcpToolRegistry::FMcpToolRegistry()
{
	PopulateTools();
}

void FMcpToolRegistry::Register(
	FName Name,
	const FString& Description,
	TSharedRef<FJsonObject> InputSchema,
	EMcpToolAccessMode AccessMode,
	FName Toolset,
	FMcpToolHandler Handler)
{
	FMcpToolAnnotations Annotations;
	Annotations.AccessMode = AccessMode;

	checkf(!NameToIndex.Contains(Name), TEXT("Duplicate MCP tool name: %s"), *Name.ToString());

	// Every tool but trace_open (which creates a session) and trace_sessions (which lists them) takes a
	// session_id: the schema gains the property, and the handler is wrapped. The wrapper swaps the call's
	// session for the one the id names and removes the argument, so the handlers, also those with a closed
	// parameter set, and both dispatch paths (tools/call and call_tool) need nothing of their own. Once the
	// handler has run, the wrapper records that the call used the trace, unless the tool only reports on it
	// (server_info) or rejected the call as invalid params: the server then counts the use and, for a
	// conversation served by its workspace's only trace, makes that trace the current one. The live tools (trace-live)
	// work on running processes, not on loaded traces, so they take no session_id.
	if (Name != FName("trace_open") && Name != FName("trace_sessions") && Toolset != FName("trace-live"))
	{
		const TSharedPtr<FJsonObject>* Properties = nullptr;
		if (InputSchema->TryGetObjectField(TEXT("properties"), Properties) && Properties->IsValid())
		{
			(*Properties)->SetObjectField(TEXT("session_id"), MakeSessionIdProp());
		}

		const bool bReadsTraceData = Name != FName("server_info");
		Handler = [Inner = MoveTemp(Handler), bReadsTraceData]
			(FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
		{
			const TSharedPtr<FJsonValue> IdValue = Args->TryGetField(TEXT("session_id"));
			if (IdValue.IsValid())
			{
				FString Id;
				if (IdValue->Type != EJson::String || !IdValue->TryGetString(Id) || Id.IsEmpty())
				{
					return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: session_id must be a non-empty string"));
				}
				FInsightsTraceSession* Found = Context.FindSession ? Context.FindSession(Id) : nullptr;
				if (Found == nullptr || !Found->IsLoaded())
				{
					return FMcpToolResult::MakeResult(FJsonDomBuilder::FObject()
						.Set(TEXT("error"), FString::Printf(TEXT("Unknown session_id '%s'. trace_sessions (toolset trace-session) lists the loaded traces."), *Id))
						.ToString<TCondensedJsonPrintPolicy>(), true);
				}
				Context.Session = Found;
				Context.SessionId = Id;
				Context.NoSessionHint.Empty();
			}
			FMcpToolResult Result = Inner(Context, IdValue.IsValid() ? WithoutSessionId(Args) : Args);
			Context.bUsedSession = bReadsTraceData && !Result.bProtocolError;
			return Result;
		};
	}

	const int32 Index = Tools.Add(MakeShared<FMcpToolDefinition>(
		Name, Description, MoveTemp(InputSchema), Annotations, Toolset, MoveTemp(Handler)));
	NameToIndex.Add(Name, Index);
}

const IMcpTool* FMcpToolRegistry::FindByName(FName ToolName) const
{
	if (const int32* Index = NameToIndex.Find(ToolName))
	{
		return &Tools[*Index].Get();
	}
	return nullptr;
}

TArray<FName> FMcpToolRegistry::GetToolsets() const
{
	TArray<FName> Toolsets;
	for (const TSharedRef<FMcpToolDefinition>& Tool : Tools)
	{
		const FName Toolset = Tool->GetToolset();
		if (!Toolset.IsNone())
		{
			Toolsets.AddUnique(Toolset);
		}
	}
	return Toolsets;
}

TArray<const IMcpTool*> FMcpToolRegistry::GetToolsInToolset(FName Toolset) const
{
	TArray<const IMcpTool*> Result;
	for (const TSharedRef<FMcpToolDefinition>& Tool : Tools)
	{
		if (Tool->GetToolset() == Toolset)
		{
			Result.Add(&Tool.Get());
		}
	}
	return Result;
}

TArray<const IMcpTool*> FMcpToolRegistry::GetTopLevelTools() const
{
	return GetToolsInToolset(NAME_None);
}

void FMcpToolRegistry::PopulateTools()
{
	const FName ToolsetCpu("trace-cpu");
	const FName ToolsetLogs("trace-logs");
	const FName ToolsetMemory("trace-memory");
	const FName ToolsetAssets("trace-assets");
	const FName ToolsetNet("trace-net");
	const FName ToolsetVerse("trace-verse");
	const FName ToolsetExport("trace-export");
	const FName ToolsetObjects("trace-objects");
	const FName ToolsetSession("trace-session");
	const FName ToolsetLive("trace-live");
	const FName ToolsetGpu("trace-gpu");

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("file_path"), MakeStringProp(TEXT("Absolute path to .utrace file")));
		Props->SetObjectField(TEXT("include_memory"), MakeBoolProp(TEXT("Enable memory/callstack analysis. Adds load time and RAM. Default false.")));
		Props->SetObjectField(TEXT("include_asset_loading"), MakeBoolProp(TEXT("Enable asset-loading (LoadTimeProfiler) analysis so trace_asset_load_requests can query it. Cheaper than memory; needs the loadtime trace channel. Default false.")));
		Props->SetObjectField(TEXT("include_net"), MakeBoolProp(TEXT("Enable NetProfiler analysis so trace_net_stats can report bytes-on-wire. Adds load time. Default false.")));
		Props->SetObjectField(TEXT("include_csv_frames"), MakeBoolProp(TEXT("Extracts the CSV profiler's row index from each 'Frame' scope (a CBOR breadcrumb) so trace_csv_frames can map trace times onto rows of an exported CSV file. This is NOT the switch for csv-channel timing scopes: those are always read and need no flag. A UEFN capture carries no row-index breadcrumbs, so has_csv_frame_data false there does not mean the trace lacks timing data -- check timer_count and top_timers instead. Default false.")));
		Props->SetObjectField(TEXT("include_objects"), MakeBoolProp(TEXT("Enable UObject snapshot analysis so the trace-objects tools can query it. This is what a UEFN memory snapshot contains -- objects, classes and their memory, and the metrics traced with each snapshot (process and GPU memory, texture streaming, quality, world) -- as opposed to the allocation tracing include_memory reads. Default false.")));
		Props->SetObjectField(TEXT("include_verse"), MakeBoolProp(TEXT("Decode VerseVM sampling (server traces captured with the verse channel) so the trace-verse tools can report Verse functions. Runs the official analysis pass; adds load time. Default false.")));
		Props->SetObjectField(TEXT("include_gpu"), MakeBoolProp(TEXT("Enable GPU profiler analysis (GPU queues, work intervals, pass and draw scopes, per-queue draw counters) so the trace-gpu tools can answer. Adds load time and memory. Default false.")));

		Register(
			"trace_open",
			TEXT("Load a .utrace file for analysis and make it this conversation's current trace. Returns its session_id: the other tools work on the current trace by default, or on the trace whose session_id they are given, so several traces can be loaded and compared. covered_s is the time between the first and last frames; duration_seconds is the time of the last event, counted from process launch, so for snapshots and late-connect captures it is process uptime, not coverage. A loaded trace holds memory until trace_close (toolset trace-session) frees it, the session cap frees it for a newer trace (never a conversation's current trace), or no conversation has used it for the grace period; trace_sessions lists the loaded traces."),
			MakeSchema(Props, RequiredList({ TEXT("file_path") })),
			EMcpToolAccessMode::Write,
			NAME_None,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				FToolArgs Reader(Args);
				FString FilePath;
				if (!Reader.String(TEXT("file_path"), FilePath) && !Reader.HasError())
				{
					return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: missing file_path"));
				}

				bool bIncludeMemory = false;
				Reader.Bool(TEXT("include_memory"), bIncludeMemory);

				bool bIncludeAssetLoading = false;
				Reader.Bool(TEXT("include_asset_loading"), bIncludeAssetLoading);

				bool bIncludeNet = false;
				Reader.Bool(TEXT("include_net"), bIncludeNet);

				bool bIncludeCsvFrames = false;
				Reader.Bool(TEXT("include_csv_frames"), bIncludeCsvFrames);

				bool bIncludeObjects = false;
				Reader.Bool(TEXT("include_objects"), bIncludeObjects);

				bool bIncludeVerse = false;
				Reader.Bool(TEXT("include_verse"), bIncludeVerse);

				bool bIncludeGpu = false;
				Reader.Bool(TEXT("include_gpu"), bIncludeGpu);
				if (Reader.HasError())
				{
					return Reader.Error();
				}

				// Checked before any trace is freed to make room for this one: a wrong path, or a file that is not a
				// trace (which would load as an empty session), must not cost a loaded trace.
				FString FileError;
				if (!IsTraceFile(FilePath, FileError))
				{
					return FMcpToolResult::MakeResult(FJsonDomBuilder::FObject()
						.Set(TEXT("error"), FileError)
						.ToString<TCondensedJsonPrintPolicy>(), true);
				}

				FString SessionId;
				TArray<FMcpEvictedSession> Evicted;
				FInsightsTraceSession& NewSession = Context.OpenSession(SessionId, Evicted);
				bool bIsError = false;
				const FString ResultText = McpTools::TraceOpen(NewSession, SessionId, Evicted, Context.ApplySessionCaps, FilePath, bIncludeMemory, bIncludeAssetLoading, bIncludeNet, bIncludeCsvFrames, bIncludeObjects, bIncludeVerse, bIncludeGpu, bIsError);
				if (bIsError)
				{
					// A failed open leaves no session behind, and the conversation without a current trace.
					Context.CloseSession(SessionId);
				}
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Register(
			"trace_session_info",
			TEXT("Return session metadata: platform, project, branch, changelist, configuration, duration, frame coverage (first_frame_s, last_frame_s, covered_s)."),
			MakeSchema(Props),
			EMcpToolAccessMode::Read,
			ToolsetCpu,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>&) -> FMcpToolResult
			{
				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}
				bool bIsError = false;
				const FString ResultText = McpTools::TraceSessionInfo(*Context.Session, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("hitch_threshold_ms"),
			MakeNumberProp(TEXT("Frame time threshold in ms to count as a hitch (default 33.3)")));

		Register(
			"trace_overview",
			TEXT("One-shot dashboard: frame coverage, avg FPS, hitch count, top 5 timers, counter/timer counts."),
			MakeSchema(Props),
			EMcpToolAccessMode::Read,
			ToolsetCpu,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				// Invalid params are protocol errors whether or not a trace is loaded, so the check comes first.
				double HitchThresholdMs = UE::InsightsMCP::CpuDefaults::HitchThresholdMs;
				if (!ReadHitchThreshold(Args, HitchThresholdMs))
				{
					return InvalidHitchThreshold();
				}
				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}
				bool bIsError = false;
				const FString ResultText = McpTools::TraceOverview(*Context.Session, HitchThresholdMs, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("top_n"), MakeIntegerProp(TEXT("Number of timers to return (default 20)")));
		Props->SetObjectField(TEXT("sort_by"), MakeEnumStringProp(
			TEXT("Sort field (default total_inclusive)"),
			{ TEXT("total_inclusive"), TEXT("total_exclusive"), TEXT("max_inclusive"), TEXT("avg_inclusive"), TEXT("count") }));
		Props->SetObjectField(TEXT("filter"), MakeStringProp(TEXT("Filter timers by name substring")));

		Register(
			"trace_timing_summary",
			TEXT("Top-N CPU timers with aggregated stats: count, total/avg/max/median inclusive+exclusive times."),
			MakeSchema(Props),
			EMcpToolAccessMode::Read,
			ToolsetCpu,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				FToolArgs Reader(Args);
				int32 TopN = UE::InsightsMCP::CpuDefaults::TopResults;
				Reader.Int(TEXT("top_n"), TopN);

				FString SortBy = TEXT("total_inclusive");
				Reader.String(TEXT("sort_by"), SortBy);

				FString Filter;
				Reader.String(TEXT("filter"), Filter);
				if (Reader.HasError())
				{
					return Reader.Error();
				}
				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}

				bool bIsError = false;
				const FString ResultText = McpTools::TraceTimingSummary(*Context.Session, TopN, SortBy, Filter, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("frame_type"), MakeEnumStringProp(
			TEXT("Frame type (default game)"), { TEXT("game"), TEXT("render") }));
		Props->SetObjectField(TEXT("hitch_threshold_ms"),
			MakeNumberProp(TEXT("Frame time threshold in ms to count as a hitch (default 33.3)")));

		Register(
			"trace_frame_summary",
			TEXT("Frame time distribution (min/max/avg/p50/p95/p99), hitch detection, and FPS."),
			MakeSchema(Props),
			EMcpToolAccessMode::Read,
			ToolsetCpu,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				double HitchThresholdMs = UE::InsightsMCP::CpuDefaults::HitchThresholdMs;
				if (!ReadHitchThreshold(Args, HitchThresholdMs))
				{
					return InvalidHitchThreshold();
				}
				FString FrameType;
				if (!ReadFrameType(Args, FrameType))
				{
					return InvalidFrameType();
				}
				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}

				bool bIsError = false;
				const FString ResultText = McpTools::TraceFrameSummary(*Context.Session, FrameType, HitchThresholdMs, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	// timer_name is checked BEFORE the session guard; the error precedence is load-bearing (parity-tested).
	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("timer_name"),
			MakeStringProp(TEXT("Timer name to inspect (exact match, then substring fallback, ignoring case). Of several matching timers, the one with the most inclusive time; the result lists the others as candidates.")));
		Props->SetObjectField(TEXT("timer_id"),
			MakeIntegerProp(TEXT("The timer's id, as timer rows and candidates report it, to pick one of the timers that share a name. Used instead of timer_name.")));
		Props->SetObjectField(TEXT("direction"), MakeEnumStringProp(
			TEXT("Direction: callers, callees, or both (default both)"),
			{ TEXT("callers"), TEXT("callees"), TEXT("both") }));
		Props->SetObjectField(TEXT("top_n"), MakeIntegerProp(TEXT("Max entries per section (default 10)")));

		Register(
			"trace_timing_calltree",
			TEXT("Butterfly view: show callers and/or callees of a timer with aggregated stats. Give timer_name or timer_id."),
			MakeSchema(Props),
			EMcpToolAccessMode::Read,
			ToolsetCpu,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				FString TimerName;
				int32 TimerIdValue = 0;
				const EArgRead NameRead = ReadStringArg(Args, TEXT("timer_name"), TimerName);
				const EArgRead IdRead = ReadIntArg(Args, TEXT("timer_id"), TimerIdValue);
				if (IdRead == EArgRead::Invalid || (IdRead == EArgRead::Valid && TimerIdValue < 0))
				{
					return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: timer_id must be an integer, 0 or greater"));
				}
				if (NameRead == EArgRead::Invalid)
				{
					return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: timer_name must be a string"));
				}
				if (NameRead == EArgRead::Absent && IdRead == EArgRead::Absent)
				{
					return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: missing timer_name (or timer_id)"));
				}
				TOptional<uint32> TimerId;
				if (IdRead == EArgRead::Valid)
				{
					TimerId = static_cast<uint32>(TimerIdValue);
				}

				FToolArgs Reader(Args);
				FString Direction = TEXT("both");
				Reader.String(TEXT("direction"), Direction);

				int32 TopN = UE::InsightsMCP::CpuDefaults::TopCallTreeEntries;
				Reader.Int(TEXT("top_n"), TopN);
				if (Reader.HasError())
				{
					return Reader.Error();
				}

				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}

				bool bIsError = false;
				const FString ResultText = McpTools::TraceTimingCalltree(*Context.Session, TimerName, TimerId, Direction, TopN, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("frame_index"), MakeIntegerProp(TEXT("Single frame index (0-based)")));
		Props->SetObjectField(TEXT("start_frame"), MakeIntegerProp(TEXT("Start of frame range (0-based)")));
		Props->SetObjectField(TEXT("end_frame"), MakeIntegerProp(TEXT("End of frame range (inclusive)")));
		Props->SetObjectField(TEXT("frame_type"), MakeEnumStringProp(
			TEXT("Frame type (default game)"), { TEXT("game"), TEXT("render") }));
		Props->SetObjectField(TEXT("thread"), MakeThreadProp());
		Props->SetObjectField(TEXT("top_n"), MakeIntegerProp(TEXT("Number of timers to return (default 20)")));

		Register(
			"trace_frame_details",
			TEXT("Show top timers active in a specific frame or frame range, on one thread (default: the frame type's own thread)."),
			MakeSchema(Props),
			EMcpToolAccessMode::Read,
			ToolsetCpu,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				int32 FrameIndex = 0;
				int32 StartFrame = 0;
				int32 EndFrame = 0;
				// Integers only: the engine's accessors would turn -0.4 into 0, "7" into 7 and a value past int32 or a
				// null into "not given", and the checks below would never see them.
				const EArgRead FrameIndexRead = ReadIntArg(Args, TEXT("frame_index"), FrameIndex);
				const EArgRead StartRead = ReadIntArg(Args, TEXT("start_frame"), StartFrame);
				const EArgRead EndRead = ReadIntArg(Args, TEXT("end_frame"), EndFrame);
				if (FrameIndexRead == EArgRead::Invalid || StartRead == EArgRead::Invalid || EndRead == EArgRead::Invalid)
				{
					return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: frame_index, start_frame and end_frame must be integers"));
				}
				const bool bHasFrameIndex = FrameIndexRead == EArgRead::Valid;
				const bool bHasStart = StartRead == EArgRead::Valid;
				const bool bHasEnd = EndRead == EArgRead::Valid;
				const bool bHasRange = bHasStart || bHasEnd;
				// A range given by one end: start_frame alone is that one frame; end_frame alone starts at frame 0.
				if (bHasStart && !bHasEnd)
				{
					EndFrame = StartFrame;
				}
				// Negative or inverted indices are malformed whatever the trace holds, so they are protocol errors
				// before the session guard; an index past the trace's frames is a tool error that names the range.
				if (bHasFrameIndex && FrameIndex < 0)
				{
					return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: frame_index must be 0 or greater"));
				}
				if (bHasRange && (StartFrame < 0 || EndFrame < StartFrame))
				{
					return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: start_frame must be 0 or greater and not exceed end_frame"));
				}
				FString FrameType;
				if (!ReadFrameType(Args, FrameType))
				{
					return InvalidFrameType();
				}
				FString Thread;
				if (!ReadThreadArg(Args, Thread))
				{
					return InvalidThread();
				}
				FToolArgs Reader(Args);
				int32 TopN = UE::InsightsMCP::CpuDefaults::TopResults;
				Reader.Int(TEXT("top_n"), TopN);
				if (Reader.HasError())
				{
					return Reader.Error();
				}
				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}

				bool bIsError = false;
				const FString ResultText = McpTools::TraceFrameDetails(*Context.Session, FrameIndex, StartFrame, EndFrame,
					FrameType, Thread, TopN, bHasFrameIndex, bHasRange, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("hitch_threshold_ms"), MakeNumberProp(TEXT("Frame time threshold in ms (default 33.3)")));
		Props->SetObjectField(TEXT("frame_type"), MakeEnumStringProp(
			TEXT("Frame type (default game)"), { TEXT("game"), TEXT("render") }));
		Props->SetObjectField(TEXT("thread"), MakeThreadProp());
		Props->SetObjectField(TEXT("top_n"), MakeIntegerProp(TEXT("Number of timers to show (default 10)")));

		Register(
			"trace_hitch_analysis",
			TEXT("Analyze hitchy frames: find which timers dominate frames exceeding a threshold, on one thread (default: the frame type's own thread)."),
			MakeSchema(Props),
			EMcpToolAccessMode::Read,
			ToolsetCpu,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				double HitchThresholdMs = UE::InsightsMCP::CpuDefaults::HitchThresholdMs;
				if (!ReadHitchThreshold(Args, HitchThresholdMs))
				{
					return InvalidHitchThreshold();
				}
				FString FrameType;
				if (!ReadFrameType(Args, FrameType))
				{
					return InvalidFrameType();
				}
				FString Thread;
				if (!ReadThreadArg(Args, Thread))
				{
					return InvalidThread();
				}
				FToolArgs Reader(Args);
				int32 TopN = UE::InsightsMCP::CpuDefaults::TopHitchTimers;
				Reader.Int(TEXT("top_n"), TopN);
				if (Reader.HasError())
				{
					return Reader.Error();
				}
				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}

				bool bIsError = false;
				const FString ResultText = McpTools::TraceHitchAnalysis(*Context.Session, HitchThresholdMs, FrameType, Thread, TopN, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	// The range, frame_type and session_id_b checks run BEFORE the session guard, as in trace_frame_details: a malformed
	// request is a protocol error whether or not a trace is loaded. The session_id_b lookup waits for the guard.
	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("range_a_start"), MakeIntegerProp(TEXT("Range A start frame (0-based)")));
		Props->SetObjectField(TEXT("range_a_end"), MakeIntegerProp(TEXT("Range A end frame (inclusive)")));
		Props->SetObjectField(TEXT("range_b_start"), MakeIntegerProp(TEXT("Range B start frame (0-based)")));
		Props->SetObjectField(TEXT("range_b_end"), MakeIntegerProp(TEXT("Range B end frame (inclusive)")));
		Props->SetObjectField(TEXT("frame_type"), MakeEnumStringProp(
			TEXT("Frame type (default game)"), { TEXT("game"), TEXT("render") }));
		Props->SetObjectField(TEXT("thread"), MakeThreadProp());
		Props->SetObjectField(TEXT("top_n"), MakeIntegerProp(TEXT("Number of timers to show (default 15)")));

		Props->SetObjectField(TEXT("session_id_b"), MakeStringProp(TEXT("Compare across traces: the session_id of the loaded trace that range B is taken from (default: the same trace as range A). Timers are then matched by name.")));

		Register(
			"trace_compare_frames",
			TEXT("Compare two frame ranges to find which timers changed the most (useful for 'why did FPS drop?'), on one thread (default: the frame type's own thread). With session_id_b, range B comes from another loaded trace, to compare two captures."),
			MakeSchema(Props, RequiredList({ TEXT("range_a_start"), TEXT("range_a_end"), TEXT("range_b_start"), TEXT("range_b_end") })),
			EMcpToolAccessMode::Read,
			ToolsetCpu,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				// Like session_id, which the registry's wrapper validates before any handler runs: a session_id_b that
				// is not a non-empty string is a protocol error whether or not a trace is loaded, as are the four ranges
				// below. The lookup waits for the session guard, since a missing range A trace is the more basic error.
				FString SessionIdB;
				const TSharedPtr<FJsonValue> IdBValue = Args->TryGetField(TEXT("session_id_b"));
				if (IdBValue.IsValid() && (IdBValue->Type != EJson::String || !IdBValue->TryGetString(SessionIdB) || SessionIdB.IsEmpty()))
				{
					return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: session_id_b must be a non-empty string"));
				}
				int32 RangeAStart = 0;
				int32 RangeAEnd = 0;
				int32 RangeBStart = 0;
				int32 RangeBEnd = 0;
				const EArgRead RangeReads[] = {
					ReadIntArg(Args, TEXT("range_a_start"), RangeAStart), ReadIntArg(Args, TEXT("range_a_end"), RangeAEnd),
					ReadIntArg(Args, TEXT("range_b_start"), RangeBStart), ReadIntArg(Args, TEXT("range_b_end"), RangeBEnd) };
				bool bRangeAbsent = false;
				bool bRangeInvalid = false;
				for (const EArgRead Read : RangeReads)
				{
					bRangeAbsent |= Read == EArgRead::Absent;
					bRangeInvalid |= Read == EArgRead::Invalid;
				}
				if (bRangeAbsent)
				{
					return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: missing required range parameters"));
				}
				if (bRangeInvalid)
				{
					return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: range_a_start, range_a_end, range_b_start and range_b_end must be integers"));
				}
				// Negative or inverted ranges are malformed whatever the traces hold; a range past a trace's frames is a
				// tool error that names it (McpTools::TraceCompareFrames).
				if (RangeAStart < 0 || RangeAEnd < RangeAStart || RangeBStart < 0 || RangeBEnd < RangeBStart)
				{
					return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: each range needs a start of 0 or greater that does not exceed its end"));
				}
				FString FrameType;
				if (!ReadFrameType(Args, FrameType))
				{
					return InvalidFrameType();
				}
				FString Thread;
				if (!ReadThreadArg(Args, Thread))
				{
					return InvalidThread();
				}
				FToolArgs Reader(Args);
				int32 TopN = UE::InsightsMCP::CpuDefaults::TopComparedTimers;
				Reader.Int(TEXT("top_n"), TopN);
				if (Reader.HasError())
				{
					return Reader.Error();
				}
				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}

				const FInsightsTraceSession* SessionB = Context.Session;
				if (!SessionIdB.IsEmpty())
				{
					SessionB = Context.FindSession ? Context.FindSession(SessionIdB) : nullptr;
					if (SessionB == nullptr || !SessionB->IsLoaded())
					{
						return FMcpToolResult::MakeResult(FJsonDomBuilder::FObject()
							.Set(TEXT("error"), FString::Printf(TEXT("Unknown session_id_b '%s'. trace_sessions (toolset trace-session) lists the loaded traces."), *SessionIdB))
							.ToString<TCondensedJsonPrintPolicy>(), true);
					}
					// Range B's trace counts as used by this call too, so that its grace starts over like Session's.
					Context.OtherSessionIds.Add(SessionIdB);
				}

				bool bIsError = false;
				const FString ResultText = McpTools::TraceCompareFrames(*Context.Session, Context.SessionId, *SessionB, SessionIdB,
					RangeAStart, RangeAEnd, RangeBStart, RangeBEnd, FrameType, Thread, TopN, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	// counter_name is checked BEFORE the session guard; the error precedence is load-bearing (parity-tested).
	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("counter_name"), MakeStringProp(TEXT("Counter name substring to search for")));
		Props->SetObjectField(TEXT("max_samples"), MakeIntegerProp(TEXT("Maximum samples to return, LTTB downsampled (default 500)")));

		Register(
			"trace_counter_values",
			TEXT("Get time-series values for a counter, LTTB downsampled to fit context."),
			MakeSchema(Props, RequiredList({ TEXT("counter_name") })),
			EMcpToolAccessMode::Read,
			ToolsetCpu,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				FToolArgs Reader(Args);
				FString CounterName;
				if (!Reader.String(TEXT("counter_name"), CounterName) && !Reader.HasError())
				{
					return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: missing counter_name"));
				}
				int32 MaxSamples = UE::InsightsMCP::CpuDefaults::MaxSeriesSamples;
				Reader.Int(TEXT("max_samples"), MaxSamples);
				if (Reader.HasError())
				{
					return Reader.Error();
				}

				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}

				bool bIsError = false;
				const FString ResultText = McpTools::TraceCounterValues(*Context.Session, CounterName, MaxSamples, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("min_verbosity"), MakeEnumStringProp(
			TEXT("Minimum verbosity level (default warning)"),
			{ TEXT("fatal"), TEXT("error"), TEXT("warning"), TEXT("display"), TEXT("log"), TEXT("verbose"), TEXT("veryverbose") }));

		Register(
			"trace_log_summary",
			TEXT("Summary of log messages: count by verbosity and top categories."),
			MakeSchema(Props),
			EMcpToolAccessMode::Read,
			ToolsetLogs,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				FString MinVerbosity = TEXT("warning");
				if (ReadStringArg(Args, TEXT("min_verbosity"), MinVerbosity) == EArgRead::Invalid || !IsLogVerbosity(MinVerbosity))
				{
					return InvalidLogVerbosity();
				}
				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}

				bool bIsError = false;
				const FString ResultText = McpTools::TraceLogSummary(*Context.Session, MinVerbosity, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("min_verbosity"), MakeEnumStringProp(
			TEXT("Minimum verbosity level (default warning)"),
			{ TEXT("fatal"), TEXT("error"), TEXT("warning"), TEXT("display"), TEXT("log"), TEXT("verbose"), TEXT("veryverbose") }));
		Props->SetObjectField(TEXT("category"), MakeStringProp(TEXT("Filter by category name substring; <uncategorized> selects the messages without a category")));
		Props->SetObjectField(TEXT("start_time"), MakeNumberProp(TEXT("Start time in seconds")));
		Props->SetObjectField(TEXT("end_time"), MakeNumberProp(TEXT("End time in seconds")));
		Props->SetObjectField(TEXT("max_messages"), MakeIntegerProp(TEXT("Maximum messages to return (default 100)")));

		Register(
			"trace_log_messages",
			TEXT("List log messages with optional filters by verbosity, category, and time range."),
			MakeSchema(Props),
			EMcpToolAccessMode::Read,
			ToolsetLogs,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				FString MinVerbosity = TEXT("warning");
				if (ReadStringArg(Args, TEXT("min_verbosity"), MinVerbosity) == EArgRead::Invalid || !IsLogVerbosity(MinVerbosity))
				{
					return InvalidLogVerbosity();
				}
				FToolArgs Reader(Args);
				FString Category;
				Reader.String(TEXT("category"), Category);

				double StartTime = -1.0;
				double EndTime = -1.0;
				Reader.Number(TEXT("start_time"), StartTime);
				Reader.Number(TEXT("end_time"), EndTime);

				int32 MaxMessages = UE::InsightsMCP::LogDefaults::MaxMessages;
				Reader.Int(TEXT("max_messages"), MaxMessages);
				if (Reader.HasError())
				{
					return Reader.Error();
				}
				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}

				bool bIsError = false;
				const FString ResultText = McpTools::TraceLogMessages(*Context.Session, MinVerbosity, Category,
					StartTime, EndTime, MaxMessages, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Register(
			"trace_memory_overview",
			TEXT("Memory-channel summary: peak bytes, peak live allocs, alloc/free totals, tags, root heaps. Requires trace_open with include_memory=true."),
			MakeSchema(Props),
			EMcpToolAccessMode::Read,
			ToolsetMemory,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>&) -> FMcpToolResult
			{
				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}
				bool bIsError = false;
				const FString ResultText = McpTools::TraceMemoryOverview(*Context.Session, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("metric"), MakeEnumStringProp(
			TEXT("Default max_total_bytes."), { TEXT("max_total_bytes"), TEXT("max_live_allocs") }));
		Props->SetObjectField(TEXT("max_samples"), MakeIntegerProp(TEXT("LTTB downsample target (default 500).")));
		Props->SetObjectField(TEXT("tag_filter"), MakeStringProp(TEXT("Optional substring filter on tag full path")));
		AddAllocKindProps(Props);

		Register(
			"trace_memory_timeline",
			TEXT("Memory bytes (or live alloc count) over time, LTTB-downsampled. Counts regular allocations by default. With tag_filter, include_heaps or include_swaps, values are running totals of the matching allocations from an allocation query, on the same time grid. Requires trace_open with include_memory=true."),
			MakeSchema(Props),
			EMcpToolAccessMode::Read,
			ToolsetMemory,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				FToolArgs Reader(Args);
				FString Metric;
				Reader.String(TEXT("metric"), Metric);

				int32 MaxSamples = UE::InsightsMCP::CpuDefaults::MaxSeriesSamples;
				Reader.Int(TEXT("max_samples"), MaxSamples);

				FString TagFilter;
				Reader.String(TEXT("tag_filter"), TagFilter);

				const FAllocKindArgs Kinds = ReadAllocKindArgs(Reader);
				if (Reader.HasError())
				{
					return Reader.Error();
				}
				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}

				bool bIsError = false;
				const FString ResultText = McpTools::TraceMemoryTimeline(*Context.Session, Metric, MaxSamples, TagFilter,
					Kinds.bIncludeAllocs, Kinds.bIncludeHeaps, Kinds.bIncludeSwaps, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("rule"), MakeStringProp(TEXT("Allocation query rule (default AaBf = growth). One of: aAf, afA, Aaf, aAfB, AaBf, aAfaBf, AfB, AaB, AafB, aABf, AaBCf, AaBfC, aABfC, AaBCfD, AoB, AiB. Lowercase a/f = alloc/free times, uppercase A-D = the time markers.")));
		Props->SetObjectField(TEXT("time_a"), MakeNumberProp(TEXT("Time marker A in seconds (window start)")));
		Props->SetObjectField(TEXT("time_b"), MakeNumberProp(TEXT("Time marker B in seconds (window end; must be > time_a)")));
		Props->SetObjectField(TEXT("time_c"), MakeNumberProp(TEXT("Time marker C in seconds (only used by rules that name it, e.g. AaBCf)")));
		Props->SetObjectField(TEXT("time_d"), MakeNumberProp(TEXT("Time marker D in seconds (only used by AaBCfD)")));
		Props->SetObjectField(TEXT("tag_filter"), MakeStringProp(TEXT("Optional substring filter on tag full path")));
		Props->SetObjectField(TEXT("top_tags_n"), MakeIntegerProp(TEXT("Max tags to return (default 20)")));
		Props->SetObjectField(TEXT("top_callstacks_per_tag_n"), MakeIntegerProp(TEXT("Max top allocations per tag (default 5)")));
		Props->SetObjectField(TEXT("timeout_ms"), MakeIntegerProp(TEXT("Hard timeout in ms (default 30000)")));
		AddAllocKindProps(Props);
		Props->SetObjectField(TEXT("group_by"), MakeEnumStringProp(
			TEXT("'tag' (default): the 'tags' array, unchanged. 'root_heap': one group per root heap (e.g. System, Video), named after it. 'callstack': one group per allocation callstack id, with the tag holding most of its bytes (top_tag) and its first max_frames frames as {module, function, file, line}. root_heap and callstack answer 'groups' (with group_by and group_count) instead of 'tags'; tag_filter still applies."),
			{ TEXT("tag"), TEXT("root_heap"), TEXT("callstack") }));
		Props->SetObjectField(TEXT("sort_by"), MakeEnumStringProp(
			TEXT("Order of tags / groups, descending: 'bytes' (default) or 'count' (allocation count)."),
			{ TEXT("bytes"), TEXT("count") }));
		Props->SetObjectField(TEXT("top_groups_n"), MakeIntegerProp(TEXT("Max root heap / callstack groups to return (default 50; non-positive uses the default). group_count reports how many matched. top_tags_n still caps group_by 'tag'.")));
		Props->SetObjectField(TEXT("max_frames"), MakeIntegerProp(TEXT("Frames per callstack group, from the innermost (default 12; non-positive uses the default). Frames are resolved only for the groups returned.")));
		Props->SetObjectField(TEXT("include_lifetime"), MakeBoolProp(TEXT("Add a 'lifetime' object: the matching allocations freed within the trace, bucketed by game frames between alloc and free (same_frame, frames_1_to_10, frames_over_10) and by time (under_1ms, 1ms_to_10ms, 10ms_to_100ms, 100ms_to_1s, over_1s), with counts, bytes, never-freed totals, window_seconds and window_frames (game frames beginning in [time_a, time_b)) to derive per-frame rates. Each tag / group gets freed_count, avg_lifetime_seconds and the three frame buckets. Pair with rule AafB for short-living allocations. Default false.")));
		Props->SetObjectField(TEXT("wait_for_symbols_ms"), MakeIntegerProp(TEXT("Wait up to this many ms (0 to 60000), before formatting frames, while the returned frames' symbols are still pending and the symbol resolver has not finished (default 0: no wait). The wait comes after the query, so the call can take up to timeout_ms plus this, and the server answers no other call meanwhile. symbols_pending in the answer reports how many remain, with a warning.")));

		Register(
			"trace_memory_growth",
			TEXT("Allocation query grouped by LLM tag (default), root heap or callstack, with resolved callstacks. Default rule AaBf returns allocations made in [time_a, time_b] still alive at time_b (growth); pass 'rule' for other queries (e.g. AaBCf for leaks, AafB for short-living churn). Counts regular allocations only by default, as Insights does; include_heaps / include_swaps add heap blocks and swap entries. include_lifetime adds alloc-to-free lifetime histograms (game frames and time). Requires trace_open with include_memory=true."),
			MakeSchema(Props, RequiredList({ TEXT("time_a"), TEXT("time_b") })),
			EMcpToolAccessMode::Read,
			ToolsetMemory,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				FToolArgs Reader(Args);
				FString Rule;
				Reader.String(TEXT("rule"), Rule);

				double TimeA = 0.0;
				double TimeB = 0.0;
				double TimeC = 0.0;
				double TimeD = 0.0;
				Reader.Number(TEXT("time_a"), TimeA);
				Reader.Number(TEXT("time_b"), TimeB);
				Reader.Number(TEXT("time_c"), TimeC);
				Reader.Number(TEXT("time_d"), TimeD);

				FString TagFilter;
				Reader.String(TEXT("tag_filter"), TagFilter);

				int32 TopTagsN = UE::InsightsMCP::MemoryDefaults::TopTags;
				int32 TopCallstacksPerTagN = UE::InsightsMCP::MemoryDefaults::TopCallstacksPerTag;
				int32 TimeoutMs = UE::InsightsMCP::MemoryDefaults::QueryTimeoutMs;
				Reader.Int(TEXT("top_tags_n"), TopTagsN);
				Reader.Int(TEXT("top_callstacks_per_tag_n"), TopCallstacksPerTagN);
				Reader.Int(TEXT("timeout_ms"), TimeoutMs);

				const FAllocKindArgs Kinds = ReadAllocKindArgs(Reader);

				FMemoryGrowthOptions Options;
				FString GroupBy;
				if (Reader.String(TEXT("group_by"), GroupBy))
				{
					if (GroupBy.Equals(TEXT("tag"), ESearchCase::IgnoreCase))
					{
						Options.GroupBy = EMemoryGrowthGroupBy::Tag;
					}
					else if (GroupBy.Equals(TEXT("root_heap"), ESearchCase::IgnoreCase))
					{
						Options.GroupBy = EMemoryGrowthGroupBy::RootHeap;
					}
					else if (GroupBy.Equals(TEXT("callstack"), ESearchCase::IgnoreCase))
					{
						Options.GroupBy = EMemoryGrowthGroupBy::Callstack;
					}
					else
					{
						Reader.Fail(TEXT("Invalid params: group_by must be tag, root_heap or callstack"));
					}
				}

				FString SortBy;
				if (Reader.String(TEXT("sort_by"), SortBy))
				{
					if (SortBy.Equals(TEXT("bytes"), ESearchCase::IgnoreCase))
					{
						Options.SortBy = EMemoryGrowthSortBy::Bytes;
					}
					else if (SortBy.Equals(TEXT("count"), ESearchCase::IgnoreCase))
					{
						Options.SortBy = EMemoryGrowthSortBy::Count;
					}
					else
					{
						Reader.Fail(TEXT("Invalid params: sort_by must be bytes or count"));
					}
				}

				Reader.Int(TEXT("top_groups_n"), Options.TopGroupsN);
				Reader.Int(TEXT("max_frames"), Options.MaxFrames);
				Reader.Bool(TEXT("include_lifetime"), Options.bIncludeLifetime);
				constexpr int32 MaxSymbolsWaitMs = UE::InsightsMCP::MemoryDefaults::MaxSymbolsWaitMs;
				if (Reader.Int(TEXT("wait_for_symbols_ms"), Options.WaitForSymbolsMs) &&
					(Options.WaitForSymbolsMs < 0 || Options.WaitForSymbolsMs > MaxSymbolsWaitMs))
				{
					Reader.Fail(FString::Printf(TEXT("Invalid params: wait_for_symbols_ms must be 0 or more, up to %d"), MaxSymbolsWaitMs));
				}

				if (Reader.HasError())
				{
					return Reader.Error();
				}
				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}

				bool bIsError = false;
				const FString ResultText = McpTools::TraceMemoryGrowth(*Context.Session, Rule, TimeA, TimeB, TimeC, TimeD, TagFilter,
					Kinds.bIncludeAllocs, Kinds.bIncludeHeaps, Kinds.bIncludeSwaps,
					TopTagsN, TopCallstacksPerTagN, TimeoutMs, Options, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("time"), MakeNumberProp(TEXT("Single timepoint in seconds. Reports allocations live at this instant (rule aAf). Mutually exclusive with the range arguments below.")));
		Props->SetObjectField(TEXT("package_filter"), MakeStringProp(TEXT("Optional case-sensitive substring on the package path (e.g. \"/MyPlugin/\"). Empty = all packages.")));
		Props->SetObjectField(TEXT("top_n"), MakeIntegerProp(TEXT("Max packages/groups to return, sorted by bytes desc; non-positive uses the default 50. group_count always reports how many matched, so raise this past it to get them all -- but note a package-grouped sweep can match tens of thousands.")));
		Props->SetObjectField(TEXT("timeout_ms"), MakeIntegerProp(TEXT("Hard timeout in ms (single timepoint: default 60000; range: default 900000)")));
		Props->SetObjectField(TEXT("time_start"), MakeNumberProp(TEXT("Range mode: first sample in seconds (omitted or negative = trace start)")));
		Props->SetObjectField(TEXT("time_end"), MakeNumberProp(TEXT("Range mode: last sample in seconds (omitted or negative = trace end)")));
		Props->SetObjectField(TEXT("sample_step"), MakeNumberProp(TEXT("Range mode: seconds between samples (default 1.0). A finer step costs nothing extra in the default lifetime mode.")));
		Props->SetObjectField(TEXT("sample_count"), MakeIntegerProp(TEXT("Range mode: evenly spaced sample count, used only when sample_step is omitted")));
		Props->SetObjectField(TEXT("times"), MakeNumberArrayProp(TEXT("Range mode: exact sample times in seconds; replaces the sample_step/sample_count grid. Sorted and de-duplicated, then held to the same sample-count ceiling as the grid.")));
		Props->SetObjectField(TEXT("group_by"), MakeEnumStringProp(
			TEXT("Range mode: 'package' (default) keys on the full package path; 'mount' collapses each path to its leading element (\"/MyPlugin/Sub/Asset\" -> \"MyPlugin\"), i.e. one row per plugin. Package paths that are not under a mount (relative config-file paths such as \".../Foo.ini\") are grouped under \"(no mount)\" rather than each becoming its own pseudo-plugin."),
			{ TEXT("package"), TEXT("mount") }));
		Props->SetObjectField(TEXT("mode"), MakeEnumStringProp(
			TEXT("Range mode: 'auto' (default) picks from the trace's own event counts. 'lifetime' reads each allocation's lifetime once, so cost does not grow with sample_count but carries a large fixed cost -- it wins above roughly a hundred samples. 'sampled' repeats the single-timepoint residency scan per sample, so it wins below that. All three return the same bytes, totals and peaks; the response reports which one ran. The two diagnostic counters are the exception -- scanned_alloc_count and matched_alloc_count count visits rather than allocations, so they are higher under 'sampled' on a dense grid."),
			{ TEXT("auto"), TEXT("lifetime"), TEXT("sampled") }));
		Props->SetObjectField(TEXT("series_top_n"), MakeIntegerProp(TEXT("Range mode: how many groups carry a per-sample bytes[] curve, by peak; non-positive uses the default 25. The rest still report an exact peak.")));

		Register(
			"trace_memory_by_package",
			TEXT("Per-package resident memory, matching Unreal Insights' Memory 'Asset (Package)' view: live allocations (rule aAf), heap/swap excluded, grouped by each allocation's innermost Asset-metadata Package. Attributes bytes to content paths rather than LLM tags, so plugin memory (everything under /PluginName/...) can be summed via package_filter. Pass 'time' for one timepoint. Pass time_start/time_end (with sample_step, sample_count, or explicit times) for a whole time series in one call. For a dense grid that path reads each allocation's lifetime once instead of rescanning per sample, so a full-trace sweep at 0.1s resolution costs about the same as at 1s; for a short grid it falls back to per-sample scans, which are cheaper there. Add group_by='mount' to get one series per plugin. Requires trace_open with include_memory=true and a trace captured with the assetmetadata channel."),
			MakeSchema(Props),
			EMcpToolAccessMode::Read,
			ToolsetMemory,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				FToolArgs Reader(Args);
				FString PackageFilter;
				Reader.String(TEXT("package_filter"), PackageFilter);

				int32 TimeoutMs = 0;
				Reader.Int(TEXT("timeout_ms"), TimeoutMs);

				double Time = 0.0;
				const bool bHasTime = Reader.Number(TEXT("time"), Time);

				int32 TopN = 0;
				const bool bHasTopN = Reader.Int(TEXT("top_n"), TopN);

				// An entry of 'times' that is not a number fails the call: skipping it would quietly shrink an explicit
				// sample list, and skipping every entry would leave ExplicitTimes empty, which TraceMemoryByPackageSeries
				// reads as "no times given" and answers with a default full-trace grid instead.
				McpTools::FPackageSeriesRequest Request;
				Reader.Number(TEXT("time_start"), Request.TimeStart);
				Reader.Number(TEXT("time_end"), Request.TimeEnd);
				Reader.Number(TEXT("sample_step"), Request.SampleStep);
				Reader.Int(TEXT("sample_count"), Request.SampleCount);
				Reader.NumberArray(TEXT("times"), Request.ExplicitTimes);
				Reader.Int(TEXT("series_top_n"), Request.SeriesTopN);
				Reader.String(TEXT("group_by"), Request.GroupBy);
				Reader.String(TEXT("mode"), Request.Mode);
				if (Reader.HasError())
				{
					return Reader.Error();
				}

				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}

				const bool bHasRange =
					Request.ExplicitTimes.Num() > 0 ||
					Reader.Has(TEXT("time_start")) ||
					Reader.Has(TEXT("time_end")) ||
					Reader.Has(TEXT("sample_step")) ||
					Reader.Has(TEXT("sample_count"));

				// The schema advertises 'time' and the range arguments as mutually exclusive,
				// so enforce it rather than running the sweep and dropping 'time' unread. A
				// caller who passes both has the wrong model of the call and needs telling,
				// not a silently different question answered.
				if (bHasRange && Reader.Has(TEXT("time")))
				{
					return FMcpToolResult::MakeResult(
						TEXT("{\"error\":\"'time' is mutually exclusive with the range arguments (time_start, time_end, sample_step, sample_count, times); pass one form or the other\"}"), true);
				}

				if (!bHasRange)
				{
					if (!bHasTime)
					{
						return FMcpToolResult::MakeResult(
							TEXT("{\"error\":\"pass 'time' for a single timepoint, or time_start/time_end (or 'times') for a series\"}"), true);
					}

					if (!bHasTopN)
					{
						TopN = UE::InsightsMCP::MemoryDefaults::TopPackages;
					}
					if (TimeoutMs <= 0)
					{
						TimeoutMs = UE::InsightsMCP::MemoryDefaults::PackageQueryTimeoutMs;
					}

					bool bIsError = false;
					const FString ResultText = McpTools::TraceMemoryByPackage(*Context.Session, Time, PackageFilter, TopN, TimeoutMs, bIsError);
					return FMcpToolResult::MakeResult(ResultText, bIsError);
				}

				Request.PackageFilter = PackageFilter;
				Request.TimeoutMs = TimeoutMs;
				if (bHasTopN)
				{
					Request.TopN = TopN;
				}

				bool bIsError = false;
				const FString ResultText = McpTools::TraceMemoryByPackageSeries(*Context.Session, Request, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("start_time"), MakeNumberProp(TEXT("Window start in seconds (negative or omitted = trace start)")));
		Props->SetObjectField(TEXT("end_time"), MakeNumberProp(TEXT("Window end in seconds (negative or omitted = trace end)")));
		Props->SetObjectField(TEXT("top_n"), MakeIntegerProp(TEXT("Max requests to return after sorting (default 100; <=0 means no limit)")));
		Props->SetObjectField(TEXT("sort_by"), MakeEnumStringProp(
			TEXT("Sort field. start_time is ascending (chronological); serialized_size/duration/package_count are descending so top_n keeps the largest/longest. Default start_time."),
			{ TEXT("start_time"), TEXT("serialized_size"), TEXT("duration"), TEXT("package_count") }));
		Props->SetObjectField(TEXT("package_name_filter"), MakeStringProp(TEXT("Optional substring matched against package path. Keep only requests containing a package whose name matches, and limit each request's packages[] to the matching packages. package_count/serialized_size still reflect the full request.")));
		Props->SetObjectField(TEXT("max_packages_per_request"), MakeIntegerProp(TEXT("Cap on packages[] entries emitted per request, after any filter (default 0 = omit per-package detail, just counts/sizes/first_package).")));

		Register(
			"trace_asset_load_requests",
			TEXT("Async-loading requests over a time window (id, name, start_time, duration_ms, unterminated, package_count, serialized_size, first_package) -- the raw data behind Unreal Insights' Asset Loading 'Requests' panel. The window selects the requests in flight at any time within it; a request that never finished in the trace counts as in flight to the end, has duration_ms -1 and unterminated true, and sorts last under duration. Use package_name_filter + max_packages_per_request to see which packages each request pulled (packages[] is present only then). Requires trace_open with include_asset_loading=true."),
			MakeSchema(Props),
			EMcpToolAccessMode::Read,
			ToolsetAssets,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				FToolArgs Reader(Args);
				double StartTime = -1.0;
				double EndTime = -1.0;
				Reader.Number(TEXT("start_time"), StartTime);
				Reader.Number(TEXT("end_time"), EndTime);

				int32 TopN = UE::InsightsMCP::AssetDefaults::TopRequests;
				Reader.Int(TEXT("top_n"), TopN);

				FString SortBy = TEXT("start_time");
				Reader.String(TEXT("sort_by"), SortBy);

				FString PackageNameFilter;
				Reader.String(TEXT("package_name_filter"), PackageNameFilter);

				int32 MaxPackagesPerRequest = 0;
				Reader.Int(TEXT("max_packages_per_request"), MaxPackagesPerRequest);
				if (Reader.HasError())
				{
					return Reader.Error();
				}
				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}

				bool bIsError = false;
				const FString ResultText = McpTools::TraceAssetLoadRequests(*Context.Session, StartTime, EndTime, TopN, SortBy,
					PackageNameFilter, MaxPackagesPerRequest, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("connection_index"), MakeIntegerProp(TEXT("Global connection index to aggregate. Omit or pass negative to auto-select the busiest connection in the chosen mode.")));
		Props->SetObjectField(TEXT("mode"), MakeEnumStringProp(
			TEXT("Packet stream to aggregate (default outgoing)."), { TEXT("outgoing"), TEXT("incoming") }));
		Props->SetObjectField(TEXT("top_n"), MakeIntegerProp(TEXT("Max event types to return, sorted by total bits (default 20)")));

		Register(
			"trace_net_stats",
			TEXT("NetProfiler bytes-on-wire per replicated object/property/RPC for a connection. Requires trace_open with include_net=true."),
			MakeSchema(Props),
			EMcpToolAccessMode::Read,
			ToolsetNet,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				FToolArgs Reader(Args);
				int32 ConnectionIndex = -1;
				Reader.Int(TEXT("connection_index"), ConnectionIndex);

				FString Mode = TEXT("outgoing");
				Reader.String(TEXT("mode"), Mode);

				int32 TopN = UE::InsightsMCP::NetDefaults::TopResults;
				Reader.Int(TEXT("top_n"), TopN);
				if (Reader.HasError())
				{
					return Reader.Error();
				}
				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}

				bool bIsError = false;
				const FString ResultText = McpTools::TraceNetStats(*Context.Session, ConnectionIndex, Mode, TopN, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("mode"), MakeEnumStringProp(
			TEXT("Packet stream to analyze (default outgoing)."), { TEXT("outgoing"), TEXT("incoming") }));
		Props->SetObjectField(TEXT("bin_ms"), MakeNumberProp(TEXT("Bandwidth window size in ms for time-binned peaks (default 100)")));
		Props->SetObjectField(TEXT("top_packets"), MakeIntegerProp(TEXT("Max byte-spike packets per connection (default 5)")));
		Props->SetObjectField(TEXT("top_write_events"), MakeIntegerProp(TEXT("Max biggest-write event types per connection (default 8)")));

		Register(
			"trace_net_hitches",
			TEXT("NetProfiler hitch analysis: per-connection byte-spike packets (timestamped), bandwidth peak windows, dropped-packet counts, and biggest-write event types. Requires trace_open with include_net=true."),
			MakeSchema(Props),
			EMcpToolAccessMode::Read,
			ToolsetNet,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				FToolArgs Reader(Args);
				FString Mode = TEXT("outgoing");
				Reader.String(TEXT("mode"), Mode);

				double BinMs = UE::InsightsMCP::NetDefaults::HitchBinMs;
				Reader.Number(TEXT("bin_ms"), BinMs);

				int32 TopPacketsN = UE::InsightsMCP::NetDefaults::TopSpikePackets;
				Reader.Int(TEXT("top_packets"), TopPacketsN);

				int32 TopWriteEventsN = UE::InsightsMCP::NetDefaults::TopWriteEvents;
				Reader.Int(TEXT("top_write_events"), TopWriteEventsN);
				if (Reader.HasError())
				{
					return Reader.Error();
				}
				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}

				bool bIsError = false;
				const FString ResultText = McpTools::TraceNetHitches(*Context.Session, Mode, BinMs, TopPacketsN, TopWriteEventsN, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("connection_index"), MakeIntegerProp(TEXT("Global connection index. Omit or pass negative to auto-select the busiest connection in the chosen mode.")));
		Props->SetObjectField(TEXT("mode"), MakeEnumStringProp(
			TEXT("Packet stream to aggregate (default outgoing)."), { TEXT("outgoing"), TEXT("incoming") }));
		Props->SetObjectField(TEXT("top_n"), MakeIntegerProp(TEXT("Max replicated classes to return, sorted by write bytes (default 20)")));

		Register(
			"trace_net_object_costs",
			TEXT("NetProfiler per-replicated-class write costs (write count + bytes on wire, incl. HugeObjectState-fragmented bytes) for a connection. Use to attribute a huge-object size to the class producing it. Requires trace_open with include_net=true."),
			MakeSchema(Props),
			EMcpToolAccessMode::Read,
			ToolsetNet,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				FToolArgs Reader(Args);
				int32 ConnectionIndex = -1;
				Reader.Int(TEXT("connection_index"), ConnectionIndex);

				FString Mode = TEXT("outgoing");
				Reader.String(TEXT("mode"), Mode);

				int32 TopN = UE::InsightsMCP::NetDefaults::TopResults;
				Reader.Int(TEXT("top_n"), TopN);
				if (Reader.HasError())
				{
					return Reader.Error();
				}
				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}

				bool bIsError = false;
				const FString ResultText = McpTools::TraceNetObjectCosts(*Context.Session, ConnectionIndex, Mode, TopN, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("connection_index"), MakeIntegerProp(TEXT("Global connection index. Omit or pass negative to auto-select the busiest connection in the chosen mode.")));
		Props->SetObjectField(TEXT("mode"), MakeEnumStringProp(
			TEXT("Packet stream to analyze (default outgoing)."), { TEXT("outgoing"), TEXT("incoming") }));
		Props->SetObjectField(TEXT("top_n"), MakeIntegerProp(TEXT("Max object classes to return, sorted by total huge bytes (default 20)")));

		Register(
			"trace_net_huge_objects",
			TEXT("Attribute HugeObjectState bytes to the object class + NetId producing them (e.g. BP_Vehicle_C). Answers 'what is going huge'. Enumerates all packet content events for the connection (can be slow). Requires trace_open with include_net=true."),
			MakeSchema(Props),
			EMcpToolAccessMode::Read,
			ToolsetNet,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				FToolArgs Reader(Args);
				int32 ConnectionIndex = -1;
				Reader.Int(TEXT("connection_index"), ConnectionIndex);

				FString Mode = TEXT("outgoing");
				Reader.String(TEXT("mode"), Mode);

				int32 TopN = UE::InsightsMCP::NetDefaults::TopResults;
				Reader.Int(TEXT("top_n"), TopN);
				if (Reader.HasError())
				{
					return Reader.Error();
				}
				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}

				bool bIsError = false;
				const FString ResultText = McpTools::TraceNetHugeObjects(*Context.Session, ConnectionIndex, Mode, TopN, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("connection_index"), MakeIntegerProp(TEXT("Global connection index. Omit or pass negative to auto-select the busiest connection in the chosen mode.")));
		Props->SetObjectField(TEXT("mode"), MakeEnumStringProp(
			TEXT("Packet stream to analyze (default outgoing)."), { TEXT("outgoing"), TEXT("incoming") }));
		Props->SetObjectField(TEXT("top_types"), MakeIntegerProp(TEXT("Max object types to return, sorted by total bytes (default 20)")));
		Props->SetObjectField(TEXT("top_components"), MakeIntegerProp(TEXT("Max components per type, sorted by bytes (default 15)")));
		Props->SetObjectField(TEXT("depth"), MakeIntegerProp(TEXT("Descendant depth relative to the object: 1 = components (default), 2 = properties inside components (property-level drill)")));

		Register(
			"trace_net_huge_object_breakdown",
			TEXT("Break down the contents of reassembled huge objects by component, per top-level object type (e.g. is the vehicle's huge cost cosmetics vs physics vs Verse). Enumerates all packet content events (can be slow). Requires trace_open with include_net=true."),
			MakeSchema(Props),
			EMcpToolAccessMode::Read,
			ToolsetNet,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				FToolArgs Reader(Args);
				int32 ConnectionIndex = -1;
				Reader.Int(TEXT("connection_index"), ConnectionIndex);

				FString Mode = TEXT("outgoing");
				Reader.String(TEXT("mode"), Mode);

				int32 TopTypesN = UE::InsightsMCP::NetDefaults::TopResults;
				Reader.Int(TEXT("top_types"), TopTypesN);

				int32 TopComponentsN = UE::InsightsMCP::NetDefaults::TopComponents;
				Reader.Int(TEXT("top_components"), TopComponentsN);

				int32 Depth = 1;
				Reader.Int(TEXT("depth"), Depth);
				if (Reader.HasError())
				{
					return Reader.Error();
				}
				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}

				bool bIsError = false;
				const FString ResultText = McpTools::TraceNetHugeObjectBreakdown(*Context.Session, ConnectionIndex, Mode, TopTypesN, TopComponentsN, Depth, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("filter"), MakeStringProp(TEXT("Case-insensitive substring on event-type name (e.g. 'Export', 'NetObjectReference'). Empty matches all.")));
		Props->SetObjectField(TEXT("connection_index"), MakeIntegerProp(TEXT("Global connection index. Omit or pass negative to auto-select the busiest connection in the chosen mode.")));
		Props->SetObjectField(TEXT("mode"), MakeEnumStringProp(
			TEXT("Packet stream to analyze (default outgoing)."), { TEXT("outgoing"), TEXT("incoming") }));
		Props->SetObjectField(TEXT("bin_seconds"), MakeNumberProp(TEXT("Time window size in seconds for the timeline (default 5)")));
		Props->SetObjectField(TEXT("top_types"), MakeIntegerProp(TEXT("Max matching event types to return, sorted by bytes (default 20)")));

		Register(
			"trace_net_event_timeline",
			TEXT("Time-binned timeline (count + bytes) of net events whose type name matches a substring filter, for a connection. Use to separate phases like loading vs gameplay (e.g. filter 'Export' for NetGUID exports). Enumerates all packet content events (can be slow). Requires trace_open with include_net=true."),
			MakeSchema(Props),
			EMcpToolAccessMode::Read,
			ToolsetNet,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				FToolArgs Reader(Args);
				int32 ConnectionIndex = -1;
				Reader.Int(TEXT("connection_index"), ConnectionIndex);

				FString Mode = TEXT("outgoing");
				Reader.String(TEXT("mode"), Mode);

				FString Filter;
				Reader.String(TEXT("filter"), Filter);

				double BinSeconds = UE::InsightsMCP::NetDefaults::TimelineBinSeconds;
				Reader.Number(TEXT("bin_seconds"), BinSeconds);

				int32 TopTypesN = UE::InsightsMCP::NetDefaults::TopResults;
				Reader.Int(TEXT("top_types"), TopTypesN);
				if (Reader.HasError())
				{
					return Reader.Error();
				}
				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}

				bool bIsError = false;
				const FString ResultText = McpTools::TraceNetEventTimeline(*Context.Session, ConnectionIndex, Mode, Filter, BinSeconds, TopTypesN, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("connection_index"), MakeIntegerProp(TEXT("Global connection index whose packets select the frames. Omit or pass negative to aggregate the frames of every connection.")));
		Props->SetObjectField(TEXT("mode"), MakeEnumStringProp(
			TEXT("Packet stream whose frames to aggregate (default outgoing)."), { TEXT("outgoing"), TEXT("incoming") }));
		Props->SetObjectField(TEXT("sort_by"), MakeEnumStringProp(
			TEXT("Sort field (default waste_bytes)."), { TEXT("waste_bytes"), TEXT("poll_waste"), TEXT("write_waste"), TEXT("write_bytes") }));
		Props->SetObjectField(TEXT("top_n"), MakeIntegerProp(TEXT("Max types, and max properties of type, to return (default 20). 0 or less returns all.")));
		Props->SetObjectField(TEXT("type"), MakeStringProp(TEXT("A type name from types (any case): also return its per-property poll counts. Those need a capture with net.Iris.Stats.RecordPropertyPollStats=1.")));

		Register(
			"trace_net_waste",
			TEXT("Iris replication waste per type-stats category, as the Network Waste view in Unreal Insights shows it: polls (objects dirty-checked), poll waste (polled with nothing to send: wasted CPU), writes, write waste (serialized then discarded, e.g. packet over budget) and the bytes of both, with poll/send/bandwidth waste percentages and totals. Categories are TypeStatsName tags of the replication bridge config, not UClasses. Iris only; recorded by the replicating process, usually the server. Requires trace_open with include_net=true."),
			MakeSchema(Props),
			EMcpToolAccessMode::Read,
			ToolsetNet,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				FToolArgs Reader(Args);
				int32 ConnectionIndex = -1;
				Reader.Int(TEXT("connection_index"), ConnectionIndex);

				FString Mode = TEXT("outgoing");
				Reader.String(TEXT("mode"), Mode);

				FString SortBy = TEXT("waste_bytes");
				Reader.String(TEXT("sort_by"), SortBy);

				int32 TopN = UE::InsightsMCP::NetDefaults::TopResults;
				Reader.Int(TEXT("top_n"), TopN);
				if (TopN <= 0)
				{
					TopN = MAX_int32;
				}

				FString Type;
				Reader.String(TEXT("type"), Type);
				if (Reader.HasError())
				{
					return Reader.Error();
				}
				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}

				bool bIsError = false;
				const FString ResultText = McpTools::TraceNetWaste(*Context.Session, ConnectionIndex, Mode, SortBy, TopN, Type, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("connection_index"), MakeIntegerProp(TEXT("Global connection index. Omit or pass negative to auto-select the busiest connection in the chosen mode.")));
		Props->SetObjectField(TEXT("mode"), MakeEnumStringProp(
			TEXT("Packet stream to analyze (default outgoing)."), { TEXT("outgoing"), TEXT("incoming") }));
		Props->SetObjectField(TEXT("filter"), MakeStringProp(TEXT("Case-insensitive substring on the object type name. Empty matches all.")));
		Props->SetObjectField(TEXT("top_types"), MakeIntegerProp(TEXT("Max object types per group (object_types, rpcs), sorted by bytes (default 20)")));
		Props->SetObjectField(TEXT("top_members"), MakeIntegerProp(TEXT("Max properties or RPCs per object type, sorted by bytes (default 15)")));

		Register(
			"trace_net_replication_breakdown",
			TEXT("Replication breakdown, as the Replication Hotspots view in Unreal Insights builds it: bytes on wire per replicated property, grouped by the object type that owns it (object_types), and per RPC, grouped by the object type it targets (rpcs), with write counts, max/avg size and each member's share of its type. Use to find which properties or RPCs of a class cost the bandwidth. Enumerates all packet content events (can be slow). Requires trace_open with include_net=true."),
			MakeSchema(Props),
			EMcpToolAccessMode::Read,
			ToolsetNet,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				FToolArgs Reader(Args);
				int32 ConnectionIndex = -1;
				Reader.Int(TEXT("connection_index"), ConnectionIndex);

				FString Mode = TEXT("outgoing");
				Reader.String(TEXT("mode"), Mode);

				FString Filter;
				Reader.String(TEXT("filter"), Filter);

				int32 TopTypesN = UE::InsightsMCP::NetDefaults::TopResults;
				Reader.Int(TEXT("top_types"), TopTypesN);

				int32 TopMembersN = UE::InsightsMCP::NetDefaults::TopComponents;
				Reader.Int(TEXT("top_members"), TopMembersN);
				if (Reader.HasError())
				{
					return Reader.Error();
				}
				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}

				bool bIsError = false;
				const FString ResultText = McpTools::TraceNetReplicationBreakdown(*Context.Session, ConnectionIndex, Mode, Filter, TopTypesN, TopMembersN, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("start_time"), MakeNumberProp(TEXT("Window start in seconds. Omitted = trace start.")));
		Props->SetObjectField(TEXT("end_time"), MakeNumberProp(TEXT("Window end in seconds. Omitted = trace end.")));
		Props->SetObjectField(TEXT("top_n"), MakeIntegerProp(TEXT("Number of functions to return (default 20)")));
		Props->SetObjectField(TEXT("sort_by"), MakeEnumStringProp(
			TEXT("Sort field (default total_inclusive)"),
			{ TEXT("total_inclusive"), TEXT("total_exclusive"), TEXT("max_inclusive"), TEXT("count") }));
		Props->SetObjectField(TEXT("filter"), MakeStringProp(TEXT("Filter functions by name substring (case-insensitive)")));

		Register(
			"trace_verse_summary",
			TEXT("Top Verse functions by sampled inclusive/exclusive time on the VerseVM sampling timeline, with per-function sample counts (bytecode vs native). exclusive_ms is the time in a function's own bytecode and native samples. file is the function's source file relative to its Verse package (only the file name when the path is absolute or outside the package) and definition_line is the first line of its definition; both are empty and 0 for native functions, VM-internal procedures and older traces. There's a row per name, file and definition_line, so a name can appear more than once: closures (spawn, branch and upon bodies, when loops, live set functions) have their function's name and file and their own line, methods of different classes can share a name (overrides, <suspends> methods), and a function moved by a Verse push gets a row for its new line. Times are sampling estimates. Requires trace_open with include_verse=true on a server trace captured with the verse channel."),
			MakeSchema(Props),
			EMcpToolAccessMode::Read,
			ToolsetVerse,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				FToolArgs Reader(Args);
				double StartTime = -1.0;
				Reader.Number(TEXT("start_time"), StartTime);

				double EndTime = -1.0;
				Reader.Number(TEXT("end_time"), EndTime);

				int32 TopN = UE::InsightsMCP::VerseDefaults::TopResults;
				Reader.Int(TEXT("top_n"), TopN);

				FString SortBy = TEXT("total_inclusive");
				Reader.String(TEXT("sort_by"), SortBy);

				FString Filter;
				Reader.String(TEXT("filter"), Filter);
				if (Reader.HasError())
				{
					return Reader.Error();
				}
				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}

				bool bIsError = false;
				const FString ResultText = McpTools::TraceVerseSummary(*Context.Session, StartTime, EndTime, TopN, SortBy, Filter, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("function_name"),
			MakeStringProp(TEXT("Verse function to inspect (exact match, then case-insensitive substring fallback)")));
		Props->SetObjectField(TEXT("file"),
			MakeStringProp(TEXT("The function's file, as trace_verse_summary reports it, to pick among functions that share the name. Case-insensitive: the exact file when a match has it, otherwise a substring")));
		Props->SetObjectField(TEXT("definition_line"),
			MakeIntegerProp(TEXT("The function's definition_line, as trace_verse_summary reports it, to pick among functions that share the name")));
		Props->SetObjectField(TEXT("start_time"), MakeNumberProp(TEXT("Window start in seconds. Omitted = trace start.")));
		Props->SetObjectField(TEXT("end_time"), MakeNumberProp(TEXT("Window end in seconds. Omitted = trace end.")));
		Props->SetObjectField(TEXT("top_n"), MakeIntegerProp(TEXT("Max entries per section: callers, callees and candidates (default 10)")));

		Register(
			"trace_verse_calltree",
			TEXT("Butterfly view of one Verse function on the VerseVM sampling timeline: its callers and callees with sampled inclusive time, plus the function's own exclusive time and bytecode/native sample counts. Several Verse functions can share a name (closures, same-named methods and overrides, functions moved by a Verse push); file and definition_line narrow them down. Of the functions left, the one with the most sampled time in the window is shown. candidates lists up to top_n of them, most time first, out of candidate_count: pass a candidate's file and definition_line to see another. Callers, callees and candidates carry file and definition_line. When the function is a native function, each caller carries call_lines: up to top_n lines in the caller's file that called it, with their sample counts, most sampled first (line 0: the call traced no line); native callees of a Verse function carry the same for their calls from it. call_lines is left out when there are none. Requires trace_open with include_verse=true."),
			MakeSchema(Props, RequiredList({ TEXT("function_name") })),
			EMcpToolAccessMode::Read,
			ToolsetVerse,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				FToolArgs Reader(Args);
				FString FunctionName;
				const bool bHasFunctionName = Reader.String(TEXT("function_name"), FunctionName);
				if (!Reader.HasError() && (!bHasFunctionName || FunctionName.TrimStartAndEnd().IsEmpty()))
				{
					return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: missing function_name"));
				}

				double StartTime = -1.0;
				Reader.Number(TEXT("start_time"), StartTime);

				double EndTime = -1.0;
				Reader.Number(TEXT("end_time"), EndTime);

				FString File;
				Reader.String(TEXT("file"), File);

				int32 DefinitionLine = 0;
				Reader.Int(TEXT("definition_line"), DefinitionLine);

				int32 TopN = UE::InsightsMCP::VerseDefaults::TopCallTreeEntries;
				Reader.Int(TEXT("top_n"), TopN);
				if (Reader.HasError())
				{
					return Reader.Error();
				}
				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}

				bool bIsError = false;
				const FString ResultText = McpTools::TraceVerseCallTree(*Context.Session, FunctionName, File, DefinitionLine, StartTime, EndTime, TopN, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("start_time"), MakeNumberProp(TEXT("Window start in seconds. Omitted = first Verse sample.")));
		Props->SetObjectField(TEXT("end_time"), MakeNumberProp(TEXT("Window end in seconds. Omitted = last Verse sample.")));
		Props->SetObjectField(TEXT("bin_seconds"), MakeNumberProp(TEXT("Window size in seconds (default 1; widened to keep at most 2000 windows)")));

		Register(
			"trace_verse_timeline",
			TEXT("Verse sample density per fixed time window (total, bytecode, native), to line Verse activity up with frame spikes or gameplay phases. Requires trace_open with include_verse=true."),
			MakeSchema(Props),
			EMcpToolAccessMode::Read,
			ToolsetVerse,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				FToolArgs Reader(Args);
				double StartTime = -1.0;
				Reader.Number(TEXT("start_time"), StartTime);

				double EndTime = -1.0;
				Reader.Number(TEXT("end_time"), EndTime);

				double BinSeconds = UE::InsightsMCP::VerseDefaults::TimelineBinSeconds;
				Reader.Number(TEXT("bin_seconds"), BinSeconds);
				if (Reader.HasError())
				{
					return Reader.Error();
				}
				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}

				bool bIsError = false;
				const FString ResultText = McpTools::TraceVerseTimeline(*Context.Session, StartTime, EndTime, BinSeconds, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("start_time"), MakeNumberProp(TEXT("Window start in seconds. Omitted = trace start.")));
		Props->SetObjectField(TEXT("end_time"), MakeNumberProp(TEXT("Window end in seconds. Omitted = trace end.")));
		Props->SetObjectField(TEXT("top_n"), MakeIntegerProp(TEXT("Number of lines to return (default 20)")));
		Props->SetObjectField(TEXT("function_name"), MakeStringProp(TEXT("Restrict to functions whose name contains this substring (case-insensitive)")));

		Register(
			"trace_verse_lines",
			TEXT("Hot Verse source lines: sampled time per (function, file, definition_line, line) from VerseVM bytecode samples and native samples carrying the line of their call, each attributed to the Verse function executing it or making the native call. A line with native samples lists native_calls: up to top_n native functions called on it, with their sample counts. Use after trace_verse_summary to find the lines inside a costly function. Requires trace_open with include_verse=true."),
			MakeSchema(Props),
			EMcpToolAccessMode::Read,
			ToolsetVerse,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				FToolArgs Reader(Args);
				double StartTime = -1.0;
				Reader.Number(TEXT("start_time"), StartTime);

				double EndTime = -1.0;
				Reader.Number(TEXT("end_time"), EndTime);

				int32 TopN = UE::InsightsMCP::VerseDefaults::TopResults;
				Reader.Int(TEXT("top_n"), TopN);

				FString FunctionName;
				Reader.String(TEXT("function_name"), FunctionName);
				if (Reader.HasError())
				{
					return Reader.Error();
				}
				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}

				bool bIsError = false;
				const FString ResultText = McpTools::TraceVerseLines(*Context.Session, StartTime, EndTime, TopN, FunctionName, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	// Raw streaming export from the live session, run as a child process of this same
	// executable in one-shot CLI mode -- the resident server never performs batch
	// extraction in-process, and the child IS the CLI byte contract so no second emitter
	// exists. Unlike the preserved inventory, the parameter set is CLOSED and
	// exhaustive: every extraction argument maps 1:1 onto a CLI flag, and an unmapped or
	// mistyped argument is a -32602 invalid-params error, never silently dropped.
	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("logger"), MakeStringProp(TEXT("CLI -logger= value: Stats, Counters, CpuProfiler, MemoryTags, MemoryTimeline, MemoryAssets, MemoryPackages, Memory, Regions, Log, CsvFrames, or *. Omitted = the CLI default (Stats+Counters+CpuProfiler).")));
		Props->SetObjectField(TEXT("mode"), MakeEnumStringProp(
			TEXT("Output format, CLI -mode= value (default json = JSONL records)."), { TEXT("json"), TEXT("csv") }));
		Props->SetObjectField(TEXT("start_time"), MakeNumberProp(TEXT("Window start in seconds, CLI -timeA= value. Omitted = trace start.")));
		Props->SetObjectField(TEXT("end_time"), MakeNumberProp(TEXT("Window end in seconds, CLI -timeB= value. Omitted = trace end.")));
		Props->SetObjectField(TEXT("timer_filter"), MakeStringProp(TEXT("CPU profiler scope name substring filter, CLI -timers= value.")));
		Props->SetObjectField(TEXT("counter_filter"), MakeStringProp(TEXT("Counter name substring filter, CLI -counter= value.")));
		Props->SetObjectField(TEXT("output_path"), MakeStringProp(TEXT("File the exported records are written to; an existing file is overwritten, unless it is a trace file. Omitted = a unique temp file is generated; the result reports the path used either way.")));

		Register(
			"trace_export_stream",
			TEXT("Export raw per-event records from the open trace to a file by running this binary as a one-shot CLI child process (records are the CLI byte contract). Returns a summary with the output path and record count. Requires trace_open."),
			MakeSchema(Props),
			EMcpToolAccessMode::Execute,
			ToolsetExport,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				// The closed argument->flag mapping.
				// output_path is the one non-flag argument: it is a spawn detail (stdout
				// redirection target), not a CLI flag.
				struct FFlagMapping
				{
					const TCHAR* ArgName;
					const TCHAR* Flag;
					bool bIsNumber;
				};
				static const FFlagMapping FlagMappings[] =
				{
					{ TEXT("logger"),         TEXT("-logger="),  false },
					{ TEXT("mode"),           TEXT("-mode="),    false },
					{ TEXT("start_time"),     TEXT("-timeA="),   true  },
					{ TEXT("end_time"),       TEXT("-timeB="),   true  },
					{ TEXT("timer_filter"),   TEXT("-timers="),  false },
					{ TEXT("counter_filter"), TEXT("-counter="), false },
				};

				TArray<FString> CliFlags;
				FString OutputPath;
				bool bHaveOutputPath = false;
				FString ModeValue;

				for (const TPair<FJsonObject::FStringType, TSharedPtr<FJsonValue>>& Arg : Args->Values)
				{
					if (MakeStringView(Arg.Key).Equals(TEXT("output_path"), ESearchCase::IgnoreCase))
					{
						if (ReadStringValue(Arg.Value, OutputPath) != EArgRead::Valid)
						{
							return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: output_path must be a string"));
						}
						bHaveOutputPath = true;
						continue;
					}

					const FFlagMapping* Mapping = nullptr;
					for (const FFlagMapping& Candidate : FlagMappings)
					{
						if (MakeStringView(Arg.Key).Equals(Candidate.ArgName, ESearchCase::IgnoreCase))
						{
							Mapping = &Candidate;
							break;
						}
					}
					if (Mapping == nullptr)
					{
						return FMcpToolResult::MakeProtocolError(-32602,
							FString::Printf(TEXT("Invalid params: unknown argument '%s' (no CLI flag mapping)"), *Arg.Key));
					}

					FString FlagValue;
					if (Mapping->bIsNumber)
					{
						double Number = 0.0;
						if (ReadNumberValue(Arg.Value, Number) != EArgRead::Valid)
						{
							return FMcpToolResult::MakeProtocolError(-32602,
								FString::Printf(TEXT("Invalid params: %s must be a finite number"), Mapping->ArgName));
						}
						// %.17g round-trips any double exactly; the child parses it with Atod.
						FlagValue = FString::Printf(TEXT("%.17g"), Number);
					}
					else
					{
						if (ReadStringValue(Arg.Value, FlagValue) != EArgRead::Valid)
						{
							return FMcpToolResult::MakeProtocolError(-32602,
								FString::Printf(TEXT("Invalid params: %s must be a string"), Mapping->ArgName));
						}
						// A quote cannot be passed through Windows command-line token quoting
						// intact, so such a value cannot be mapped onto a flag -- reject rather
						// than silently altering what the child extracts.
						if (FlagValue.Contains(TEXT("\"")))
						{
							return FMcpToolResult::MakeProtocolError(-32602,
								FString::Printf(TEXT("Invalid params: %s must not contain a quote character"), Mapping->ArgName));
						}
						// The launcher only quotes a flag containing a literal space, so a tab or
						// newline would reach the child as a second argument.
						if (FlagValue.FindLastCharByPredicate(&FChar::IsControl) != INDEX_NONE)
						{
							return FMcpToolResult::MakeProtocolError(-32602,
								FString::Printf(TEXT("Invalid params: %s must not contain tab, newline, or other control characters"), Mapping->ArgName));
						}
						if (MakeStringView(Arg.Key).Equals(TEXT("mode"), ESearchCase::IgnoreCase))
						{
							ModeValue = FlagValue;
						}
						else if (MakeStringView(Arg.Key).Equals(TEXT("logger"), ESearchCase::IgnoreCase))
						{
							// The child exits 0 on an unrecognized -logger= (frozen CLI contract),
							// emitting only the session record -- passing it through would report
							// a typo as a successful, near-empty export.
							FTraceExportOptions Probe;
							Probe.Logger = FlagValue;
							Probe.ResolveLoggerFlags();
							if (!Probe.HasAnyLoggerEnabled())
							{
								return FMcpToolResult::MakeProtocolError(-32602,
									FString::Printf(TEXT("Invalid params: unknown logger '%s' (see the logger description for accepted values)"), *FlagValue));
							}
						}
					}
					CliFlags.Add(FString(Mapping->Flag) + FlagValue);
				}

				// Session guard AFTER argument validation (malformed requests are protocol
				// errors regardless of state) but BEFORE any file is created for the export.
				if (Context.Session == nullptr || !Context.Session->IsLoaded())
				{
					return NoTraceLoaded(Context);
				}

				const bool bCsvMode = ModeValue.Equals(TEXT("Csv"), ESearchCase::IgnoreCase);
				if (!bHaveOutputPath)
				{
					OutputPath = FPaths::CreateTempFilename(FPlatformProcess::UserTempDir(),
						TEXT("TraceExport-"), bCsvMode ? TEXT(".csv") : TEXT(".jsonl"));
				}

				// An unwritable path is invalid-params detected BEFORE the child is spawned. A trace file at output_path would
				// be lost, the loaded one included (the child would then read an empty file).
				TUniquePtr<IFileHandle> OutputFile;
				if (TOptional<FMcpToolResult> Error = OpenExportOutputFile(OutputPath, TEXT("output_path"), OutputFile))
				{
					return MoveTemp(*Error);
				}

				bool bIsError = false;
				const FString ResultText = McpTools::TraceExportStream(*Context.Session, CliFlags, OutputPath, MoveTemp(OutputFile), bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	// Closed parameter set: an unknown argument is a -32602 invalid-params error, never silently dropped.
	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("start_time"), MakeNumberProp(TEXT("Window start in seconds; regions OVERLAPPING the window are returned. Omitted = trace start.")));
		Props->SetObjectField(TEXT("end_time"), MakeNumberProp(TEXT("Window end in seconds. Omitted = trace end.")));
		Props->SetObjectField(TEXT("name_filter"), MakeStringProp(TEXT("Case-insensitive substring on region name. Omitted = all regions.")));
		Props->SetObjectField(TEXT("top_n"), MakeIntegerProp(TEXT("Max regions (or names, with group_by_name) to return after sorting (default 100; 0 = all). matched tells how many passed the filters.")));
		Props->SetObjectField(TEXT("sort_by"), MakeEnumStringProp(
			TEXT("Order before top_n applies: begin_time (ascending, default) or duration (longest first; unterminated regions last; names by total_s)."),
			{ TEXT("begin_time"), TEXT("duration") }));
		Props->SetObjectField(TEXT("group_by_name"), MakeBoolProp(TEXT("One row per region name instead of one per region: count, unterminated, total_s, max_s, first_begin_s. Default false.")));

		Register(
			"trace_regions",
			TEXT("List trace regions (named time spans): name, begin_s, end_s, duration_s, the top_n (default 100) by begin time or duration, or summarized per name with group_by_name. An unterminated region reports end_s and duration_s as -1.0, matching the CLI region record, and counts as extending to trace end for the window test. Requires trace_open."),
			MakeSchema(Props),
			EMcpToolAccessMode::Read,
			ToolsetCpu,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				double StartTime = -1.0;
				double EndTime = -1.0;
				FString NameFilter;
				int32 TopN = UE::InsightsMCP::CpuDefaults::TopRegions;
				FString SortBy = TEXT("begin_time");
				bool bGroupByName = false;

				for (const TPair<FJsonObject::FStringType, TSharedPtr<FJsonValue>>& Arg : Args->Values)
				{
					// By JSON type: the engine's accessors would read a number out of a string ("ten" becomes 0) and a
					// boolean out of "yes", so a typed check is what makes a wrong argument an error instead of a surprise.
					// A time must also be finite: the engine's reader makes infinity of inf or of a number past the
					// double range, and NaN of nan, and a window bound at either would select nothing or not apply.
					const TSharedPtr<FJsonValue>& Value = Arg.Value;
					if (MakeStringView(Arg.Key).Equals(TEXT("top_n"), ESearchCase::IgnoreCase))
					{
						if (ReadIntValue(Value, TopN) != EArgRead::Valid)
						{
							return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: top_n must be an integer"));
						}
					}
					else if (MakeStringView(Arg.Key).Equals(TEXT("sort_by"), ESearchCase::IgnoreCase))
					{
						if (!Value.IsValid() || Value->Type != EJson::String || !Value->TryGetString(SortBy)
							|| !(SortBy.Equals(TEXT("begin_time"), ESearchCase::IgnoreCase) || SortBy.Equals(TEXT("duration"), ESearchCase::IgnoreCase)))
						{
							return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: sort_by must be begin_time or duration"));
						}
					}
					else if (MakeStringView(Arg.Key).Equals(TEXT("group_by_name"), ESearchCase::IgnoreCase))
					{
						if (!Value.IsValid() || Value->Type != EJson::Boolean || !Value->TryGetBool(bGroupByName))
						{
							return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: group_by_name must be a boolean"));
						}
					}
					else if (MakeStringView(Arg.Key).Equals(TEXT("start_time"), ESearchCase::IgnoreCase))
					{
						if (!Value.IsValid() || Value->Type != EJson::Number || !Value->TryGetNumber(StartTime) || !FMath::IsFinite(StartTime))
						{
							return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: start_time must be a finite number"));
						}
					}
					else if (MakeStringView(Arg.Key).Equals(TEXT("end_time"), ESearchCase::IgnoreCase))
					{
						if (!Value.IsValid() || Value->Type != EJson::Number || !Value->TryGetNumber(EndTime) || !FMath::IsFinite(EndTime))
						{
							return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: end_time must be a finite number"));
						}
					}
					else if (MakeStringView(Arg.Key).Equals(TEXT("name_filter"), ESearchCase::IgnoreCase))
					{
						if (!Value.IsValid() || Value->Type != EJson::String || !Value->TryGetString(NameFilter))
						{
							return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: name_filter must be a string"));
						}
					}
					else
					{
						return FMcpToolResult::MakeProtocolError(-32602,
							FString::Printf(TEXT("Invalid params: unknown argument '%s'"), *Arg.Key));
					}
				}

				// Session guard AFTER argument validation: malformed requests are protocol
				// errors regardless of state (matches trace_export_stream).
				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}

				bool bIsError = false;
				const FString ResultText = McpTools::TraceRegions(*Context.Session, StartTime, EndTime, NameFilter, TopN, SortBy.ToLower(), bGroupByName, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	// Closed parameter set: an unknown argument is a -32602 invalid-params error, never silently dropped.
	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("start_time"), MakeNumberProp(TEXT("Window start in seconds; pairs whose time falls inside the window are returned. Omitted = trace start.")));
		Props->SetObjectField(TEXT("end_time"), MakeNumberProp(TEXT("Window end in seconds. Omitted = trace end.")));
		Props->SetObjectField(TEXT("max_samples"), MakeIntegerProp(TEXT("Maximum pairs to return, LTTB downsampled (default 500) -- the trace_counter_values convention. At or below the target the full in-window sequence is returned.")));

		Register(
			"trace_csv_frames",
			TEXT("Time-ordered (time, csv_frame) pairs: the CSV profiler frame number decoded from the RHI 'Frame' scope's breadcrumb -- one pair per frame, at the earliest start of that frame's breadcrumb on any thread, no scope key, matching the CLI csv_frame_number record. Requires trace_open with include_csv_frames=true."),
			MakeSchema(Props),
			EMcpToolAccessMode::Read,
			ToolsetCpu,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				double StartTime = -1.0;
				double EndTime = -1.0;
				int32 MaxSamples = UE::InsightsMCP::CpuDefaults::MaxSeriesSamples;

				for (const TPair<FJsonObject::FStringType, TSharedPtr<FJsonValue>>& Arg : Args->Values)
				{
					if (MakeStringView(Arg.Key).Equals(TEXT("start_time"), ESearchCase::IgnoreCase))
					{
						if (ReadNumberValue(Arg.Value, StartTime) != EArgRead::Valid)
						{
							return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: start_time must be a finite number"));
						}
					}
					else if (MakeStringView(Arg.Key).Equals(TEXT("end_time"), ESearchCase::IgnoreCase))
					{
						if (ReadNumberValue(Arg.Value, EndTime) != EArgRead::Valid)
						{
							return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: end_time must be a finite number"));
						}
					}
					else if (MakeStringView(Arg.Key).Equals(TEXT("max_samples"), ESearchCase::IgnoreCase))
					{
						if (ReadIntValue(Arg.Value, MaxSamples) != EArgRead::Valid)
						{
							return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: max_samples must be an integer"));
						}
					}
					else
					{
						return FMcpToolResult::MakeProtocolError(-32602,
							FString::Printf(TEXT("Invalid params: unknown argument '%s'"), *Arg.Key));
					}
				}

				// Session guard AFTER argument validation: malformed requests are protocol
				// errors regardless of state (matches trace_export_stream / trace_regions).
				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}

				bool bIsError = false;
				const FString ResultText = McpTools::TraceCsvFrames(*Context.Session, StartTime, EndTime, MaxSamples, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	// Closed parameter set: an unknown argument is a -32602 invalid-params error, never silently dropped.
	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("start_time"), MakeNumberProp(TEXT("Window start in seconds, clamped to the GPU data. Omitted = start of the GPU data.")));
		Props->SetObjectField(TEXT("end_time"), MakeNumberProp(TEXT("Window end in seconds, clamped to the GPU data. Omitted = end of the GPU data.")));

		Register(
			"trace_gpu_queues",
			TEXT("List the GPU queues with GPU busy, wait and idle time over a time range (from the GpuWork/GpuWait work timeline). Busy time is per queue. Several queues can be busy at the same time, in the same frame and the same time window, so do not add the busy times of different queues: the sum counts overlapping work more than once, and can be more than the range. A GpuWork/GpuWait interval counts whole when it starts in [start_time, end_time); in a short range busy + wait can be more than the range, and idle is then 0. The range is the part of the window with GPU data: time before the first or after the last GPU interval is not idle. Requires trace_open with include_gpu=true."),
			MakeSchema(Props),
			EMcpToolAccessMode::Read,
			ToolsetGpu,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				double StartTime = -1.0;
				double EndTime = -1.0;

				for (const TPair<FJsonObject::FStringType, TSharedPtr<FJsonValue>>& Arg : Args->Values)
				{
					const FStringView Key = MakeStringView(Arg.Key);
					const TSharedPtr<FJsonValue>& Value = Arg.Value;
					FString Invalid;
					if (ReadGpuWindowArg(Key, Value, StartTime, EndTime, Invalid))
					{
						if (!Invalid.IsEmpty())
						{
							return FMcpToolResult::MakeProtocolError(-32602, Invalid);
						}
					}
					else
					{
						return FMcpToolResult::MakeProtocolError(-32602,
							FString::Printf(TEXT("Invalid params: unknown argument '%s'"), *Arg.Key));
					}
				}

				// A negative value means omitted, so only a window with both edges given can be backwards.
				if (StartTime >= 0.0 && EndTime >= 0.0 && StartTime >= EndTime)
				{
					return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: start_time must be less than end_time"));
				}

				// Session guard AFTER argument validation: malformed requests are protocol
				// errors regardless of state.
				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}

				bool bIsError = false;
				const FString ResultText = McpTools::TraceGpuQueues(*Context.Session, StartTime, EndTime, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	// Closed parameter set: an unknown argument is a -32602 invalid-params error, never silently dropped.
	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("budget_ms"), MakeNumberProp(TEXT("GPU budget per frame in ms. Default 33.3, too high for 60 fps.")));
		Props->SetObjectField(TEXT("start_time"), MakeNumberProp(TEXT("Only frames whose start is at or after this time, in seconds.")));
		Props->SetObjectField(TEXT("end_time"), MakeNumberProp(TEXT("Only frames whose start is before this time, in seconds.")));
		Props->SetObjectField(TEXT("top_n"), MakeIntegerProp(TEXT("Worst frames to list (default 10, at most 100).")));

		Register(
			"trace_gpu_frame_summary",
			TEXT("GPU time per GPU frame (union of GpuWork intervals across queues, the value of stat unit GPU and CSV GPUTime in engine builds since 2026-11-16; captures from older builds can have a higher CSV value, and RHIs that measure their own GPU frame time can differ), and the busiest queue's time per frame: distributions, frames over budget_ms, per-queue busy and wait time, and the worst frames. A frame starts (start_s) at its first GpuWork on the first Graphics queue (GPU0-Graphics0), and its span ends at the next frame's start. The last frame of a trace_gpu_overview region can have a span of 0; a window of that region then leaves it out. Busy time is per queue: several queues can be busy at the same time in one frame, so the busy times of different queues do not add up to the GPU time, and the busiest queue's time can be above it. In worst_frames, gpu_time_ms above span_ms means some of the frame's work ran outside its span. Pass a real budget_ms; the default 33.3 is too high for 60 fps. Requires trace_open with include_gpu=true."),
			MakeSchema(Props),
			EMcpToolAccessMode::Read,
			ToolsetGpu,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				double BudgetMs = UE::InsightsMCP::GpuDefaults::BudgetMs;
				bool bBudgetGiven = false;
				double StartTime = -1.0;
				double EndTime = -1.0;
				int32 TopN = UE::InsightsMCP::GpuDefaults::TopWorstFrames;

				for (const TPair<FJsonObject::FStringType, TSharedPtr<FJsonValue>>& Arg : Args->Values)
				{
					const FStringView Key = MakeStringView(Arg.Key);
					const TSharedPtr<FJsonValue>& Value = Arg.Value;
					FString Invalid;
					if (ReadGpuWindowArg(Key, Value, StartTime, EndTime, Invalid))
					{
						if (!Invalid.IsEmpty())
						{
							return FMcpToolResult::MakeProtocolError(-32602, Invalid);
						}
					}
					else if (ReadGpuBudgetArg(Key, Value, BudgetMs, bBudgetGiven, Invalid))
					{
						if (!Invalid.IsEmpty())
						{
							return FMcpToolResult::MakeProtocolError(-32602, Invalid);
						}
					}
					else if (Key.Equals(TEXT("top_n"), ESearchCase::IgnoreCase))
					{
						if (ReadIntValue(Value, TopN) != EArgRead::Valid || TopN < 0)
						{
							return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: top_n must be an integer of 0 or more"));
						}
					}
					else
					{
						return FMcpToolResult::MakeProtocolError(-32602,
							FString::Printf(TEXT("Invalid params: unknown argument '%s'"), *Arg.Key));
					}
				}

				// A negative value means omitted, so only a window with both edges given can be backwards.
				if (StartTime >= 0.0 && EndTime >= 0.0 && StartTime >= EndTime)
				{
					return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: start_time must be less than end_time"));
				}

				// Capped here, so the answer echoes the value used.
				TopN = FMath::Min(TopN, UE::InsightsMCP::GpuDefaults::MaxWorstFrames);

				// Session guard AFTER argument validation: malformed requests are protocol
				// errors regardless of state.
				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}

				bool bIsError = false;
				const FString ResultText = McpTools::TraceGpuFrameSummary(*Context.Session, BudgetMs, bBudgetGiven, StartTime, EndTime, TopN, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	// Closed parameter set: an unknown argument is a -32602 invalid-params error, never silently dropped.
	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("budget_ms"), MakeNumberProp(TEXT("GPU budget per frame in ms. Default 33.3, too high for 60 fps.")));

		Register(
			"trace_gpu_overview",
			TEXT("One-shot GPU dashboard: whether the trace has GPU data and which kinds (work timeline, breadcrumbs, RDG pass-name scopes from r.RDG.Events 3, not all RDG scopes, draw events; build settings can limit the breadcrumbs to the scopes that GPU stats need), the GPU queues with their busy time (per queue; queues can overlap, so do not add them), GPU frame time stats (union of GpuWork; stat unit GPU can differ on RHIs that measure their own GPU frame time) and frames over budget_ms. gpu_data is none (no GPU queue), empty (GPU queues without GPU work, wait or breadcrumb scopes, as a -nullrhi run has: no GPU times) or available. Call this first for GPU questions. Requires trace_open with include_gpu=true."),
			MakeSchema(Props),
			EMcpToolAccessMode::Read,
			ToolsetGpu,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				double BudgetMs = UE::InsightsMCP::GpuDefaults::BudgetMs;
				bool bBudgetGiven = false;

				for (const TPair<FJsonObject::FStringType, TSharedPtr<FJsonValue>>& Arg : Args->Values)
				{
					FString Invalid;
					if (ReadGpuBudgetArg(MakeStringView(Arg.Key), Arg.Value, BudgetMs, bBudgetGiven, Invalid))
					{
						if (!Invalid.IsEmpty())
						{
							return FMcpToolResult::MakeProtocolError(-32602, Invalid);
						}
					}
					else
					{
						return FMcpToolResult::MakeProtocolError(-32602,
							FString::Printf(TEXT("Invalid params: unknown argument '%s'"), *Arg.Key));
					}
				}

				// Session guard AFTER argument validation: malformed requests are protocol
				// errors regardless of state.
				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}

				bool bIsError = false;
				const FString ResultText = McpTools::TraceGpuOverview(*Context.Session, BudgetMs, bBudgetGiven, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("start_time"), MakeNumberProp(TEXT("Only scopes in GPU frames whose start is at or after this time, in seconds.")));
		Props->SetObjectField(TEXT("end_time"), MakeNumberProp(TEXT("Only scopes in GPU frames whose start is before this time, in seconds.")));
		Props->SetObjectField(TEXT("queue"), MakeStringProp(TEXT("\"all\" (default), a queue type (\"graphics\", \"compute\", \"copy\") or a queue name (\"GPU0-Compute0\").")));
		Props->SetObjectField(TEXT("top_n"), MakeIntegerProp(TEXT("Rows per list of a queue: its passes, and its scopes outside the scene scope (default 20, at most 100).")));
		Props->SetObjectField(TEXT("filter"), MakeStringProp(TEXT("Only passes and outside scopes whose name holds this text, with no case difference.")));

		Register(
			"trace_gpu_pass_summary",
			TEXT("Top GPU passes per queue over a time range, with GPU time statistics: frame count (GPU frames with the pass), total, ms per GPU frame, min/avg/max per frame (the pass time summed over each frame), busy time (overlap with GpuWork on the queue), wait time (overlap with GpuWait: the queue waits for another queue) and draw counts. Names are the timer name, then the values of the scope (RDGEvent - TAA). Names differ from the Insights Timing view: a format is not filled in, it follows the values in brackets (Atlas - 0, 1024, 1024 [%u %ux%u]). A pass is a child of the scene scope (MobileSceneRender or Scene, else Frame; RDGEvent and ParallelDraw wrappers are looked through). outside_scopes lists, with the same values, the work outside the scene scope (UI, streaming, end of frame): the highest scopes that are not under it and do not hold it; a Frame scope is never one of them. Only these scopes are listed: to see inside a pass, or any other scope, use trace_gpu_pass_breakdown. Times are GPU times per queue: queues run at the same time, do not add them. A pass time can include wait and idle time: busy_ms is the GPU work in it, wait_ms the time its queue waits for another queue, and the rest is idle. In Debug, DebugGame and Development builds, names can hold per-frame values (counts, sizes), so one scope can be split over many rows; trace_gpu_overview gives the build configuration. Traces with draw events can have inflated GPU times. Requires trace_open with include_gpu=true."),
			MakeSchema(Props),
			EMcpToolAccessMode::Read,
			ToolsetGpu,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				McpTools::FGpuPassArgs PassArgs;
				int32 TopN = UE::InsightsMCP::GpuDefaults::TopPasses;

				for (const TPair<FJsonObject::FStringType, TSharedPtr<FJsonValue>>& Arg : Args->Values)
				{
					const FStringView Key = MakeStringView(Arg.Key);
					FString Invalid;
					if (ReadGpuWindowArg(Key, Arg.Value, PassArgs.StartTime, PassArgs.EndTime, Invalid)
						|| ReadGpuQueueArg(Key, Arg.Value, PassArgs.Queue, Invalid))
					{
						if (!Invalid.IsEmpty())
						{
							return FMcpToolResult::MakeProtocolError(-32602, Invalid);
						}
					}
					else if (Key.Equals(TEXT("top_n"), ESearchCase::IgnoreCase))
					{
						if (ReadIntValue(Arg.Value, TopN) != EArgRead::Valid || TopN < 0)
						{
							return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: top_n must be an integer of 0 or more"));
						}
					}
					else if (Key.Equals(TEXT("filter"), ESearchCase::IgnoreCase))
					{
						if (!Arg.Value.IsValid() || Arg.Value->Type != EJson::String)
						{
							return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: filter must be a string"));
						}
						PassArgs.Filter = Arg.Value->AsString();
					}
					else
					{
						return FMcpToolResult::MakeProtocolError(-32602,
							FString::Printf(TEXT("Invalid params: unknown argument '%s'"), *Arg.Key));
					}
				}
				if (PassArgs.StartTime >= 0.0 && PassArgs.EndTime >= 0.0 && PassArgs.StartTime >= PassArgs.EndTime)
				{
					return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: start_time must be less than end_time"));
				}
				TopN = FMath::Min(TopN, UE::InsightsMCP::GpuDefaults::MaxPassRows);

				// Session guard AFTER argument validation: malformed requests are protocol
				// errors regardless of state.
				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}

				return MakeGpuPassResult(McpTools::TraceGpuPassSummary(*Context.Session, PassArgs, TopN));
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("pass"), MakeStringArrayProp(TEXT("1 to 20 scope names, as the GPU tools show them (e.g. \"MobileBasePass\", \"RDGEvent - TAA\"), matched by their exact text, case included. Any scope, not only a pass.")));
		Props->SetObjectField(TEXT("group_by"), MakeEnumStringProp(
			TEXT("How the draws are grouped (default material)."),
			{ TEXT("material"), TEXT("mesh"), TEXT("material_mesh") }));
		Props->SetObjectField(TEXT("top_n"), MakeIntegerProp(TEXT("Draw groups per pass and queue (default 15, at most 100).")));
		Props->SetObjectField(TEXT("start_time"), MakeNumberProp(TEXT("Only scopes in GPU frames whose start is at or after this time, in seconds.")));
		Props->SetObjectField(TEXT("end_time"), MakeNumberProp(TEXT("Only scopes in GPU frames whose start is before this time, in seconds.")));
		Props->SetObjectField(TEXT("queue"), MakeStringProp(TEXT("\"all\" (default), a queue type (\"graphics\", \"compute\", \"copy\") or a queue name (\"GPU0-Compute0\").")));

		Register(
			"trace_gpu_pass_breakdown",
			TEXT("Inside one or more GPU passes (or any GPU scope, by name): the top draw events (MaterialDrawEvent) grouped by material, mesh, or both, with draw count, instance count and GPU time, and the draw time, the busy time (GpuWork) and the wait time (GpuWait) of the pass. Draws are counted at any depth under the pass. The scopes inside a pass are not listed; to see one whose name is known, call again with its name. Names are the timer name, then the values of the scope, as trace_gpu_pass_summary shows them, not as the Insights Timing view shows them. In Debug, DebugGame and Development builds, names can hold per-frame values (counts, sizes), so one scope can have many names, and a pass name matches only one of them; trace_gpu_overview gives the build configuration. Per queue. Draw events must be on in the capture (r.RHISetGPUCaptureOptions 1); they can inflate GPU times, so use the ranking more than the absolute numbers. Requires trace_open with include_gpu=true."),
			MakeSchema(Props, RequiredList({ TEXT("pass") })),
			EMcpToolAccessMode::Read,
			ToolsetGpu,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				McpTools::FGpuPassArgs PassArgs;
				TArray<FString> PassNames;
				McpTools::EGpuDrawGroupBy GroupBy = McpTools::EGpuDrawGroupBy::Material;
				int32 TopN = UE::InsightsMCP::GpuDefaults::TopDrawGroups;

				for (const TPair<FJsonObject::FStringType, TSharedPtr<FJsonValue>>& Arg : Args->Values)
				{
					const FStringView Key = MakeStringView(Arg.Key);
					FString Invalid;
					if (ReadGpuWindowArg(Key, Arg.Value, PassArgs.StartTime, PassArgs.EndTime, Invalid)
						|| ReadGpuQueueArg(Key, Arg.Value, PassArgs.Queue, Invalid)
						|| ReadGpuPassNamesArg(Key, Arg.Value, PassNames, Invalid))
					{
						if (!Invalid.IsEmpty())
						{
							return FMcpToolResult::MakeProtocolError(-32602, Invalid);
						}
					}
					else if (Key.Equals(TEXT("top_n"), ESearchCase::IgnoreCase))
					{
						if (ReadIntValue(Arg.Value, TopN) != EArgRead::Valid || TopN < 0)
						{
							return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: top_n must be an integer of 0 or more"));
						}
					}
					else if (Key.Equals(TEXT("group_by"), ESearchCase::IgnoreCase))
					{
						FString Text;
						const bool bIsString = ReadNonEmptyString(Arg.Value, Text) == EArgRead::Valid;
						if (bIsString && Text.Equals(TEXT("material"), ESearchCase::IgnoreCase))
						{
							GroupBy = McpTools::EGpuDrawGroupBy::Material;
						}
						else if (bIsString && Text.Equals(TEXT("mesh"), ESearchCase::IgnoreCase))
						{
							GroupBy = McpTools::EGpuDrawGroupBy::Mesh;
						}
						else if (bIsString && Text.Equals(TEXT("material_mesh"), ESearchCase::IgnoreCase))
						{
							GroupBy = McpTools::EGpuDrawGroupBy::MaterialMesh;
						}
						else
						{
							return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: group_by must be \"material\", \"mesh\" or \"material_mesh\""));
						}
					}
					else
					{
						return FMcpToolResult::MakeProtocolError(-32602,
							FString::Printf(TEXT("Invalid params: unknown argument '%s'"), *Arg.Key));
					}
				}
				if (PassNames.IsEmpty())
				{
					return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: pass is required"));
				}
				if (PassArgs.StartTime >= 0.0 && PassArgs.EndTime >= 0.0 && PassArgs.StartTime >= PassArgs.EndTime)
				{
					return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: start_time must be less than end_time"));
				}
				TopN = FMath::Min(TopN, UE::InsightsMCP::GpuDefaults::MaxPassRows);

				// Session guard AFTER argument validation: malformed requests are protocol
				// errors regardless of state.
				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}

				return MakeGpuPassResult(McpTools::TraceGpuPassBreakdown(*Context.Session, PassArgs, PassNames, GroupBy, TopN));
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Register(
			"trace_object_overview",
			TEXT("UObject snapshot summary: object count, class count, references, and the system/video memory those objects account for. This is the right tool for a UEFN memory snapshot; trace_memory_* reads allocation tracing, which a snapshot does not contain. When snapshot_count is above 1, the counts and memory are summed across snapshots, and snapshot_time_seconds and traced_object_array_num are the last snapshot's. total_system_memory_bytes and total_video_memory_bytes are sums of the objects' exclusive sizes. has_total_memory_sizes is true when objects have inclusive sizes (their own size plus the objects outered to them), which this server computes for every snapshot. has_traced_total_memory_sizes is true when the runtime also traced totals (obj.TraceSnapshot totals); totals_check then compares them with the inclusive sizes per snapshot: traced_above_bytes is memory the traced totals hold and the inclusive sizes leave out (e.g. garbage sub-objects, texture mips not resident), inclusive_above_bytes the reverse, each byte on the object and class where it arises; per class, compared_object_count counts the objects compared, not every instance. outer_missing_* are objects whose outer the snapshot does not hold; they are roots of the inclusive sizes. outer_missing_traced_bytes is their traced totals, which an ancestor's traced total can also hold through their untraced outer, so they can be part of traced_above_bytes. Requires trace_open with include_objects=true."),
			MakeSchema(Props),
			EMcpToolAccessMode::Read,
			ToolsetObjects,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>&) -> FMcpToolResult
			{
				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}
				bool bIsError = false;
				const FString ResultText = McpTools::TraceObjectOverview(*Context.Session, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("top_n"), MakeIntegerProp(TEXT("Number of classes to return (default 25). Pass 0 for all.")));
		Props->SetObjectField(TEXT("sort_by"), MakeStringProp(TEXT("Sort field: instance_count (default), system_bytes, or video_bytes.")));
		Props->SetObjectField(TEXT("filter"), MakeStringProp(TEXT("Case-sensitive substring match on the class name.")));
		Register(
			"trace_object_classes",
			TEXT("Per-class instance counts and memory from the UObject snapshot, ranked. Sort by instance_count to find what there is a lot of, or by system_bytes to find what is large. Counts and memory are summed across the trace's snapshots, so to see which classes are growing, compare two snapshot traces taken minutes apart. Requires trace_open with include_objects=true."),
			MakeSchema(Props),
			EMcpToolAccessMode::Read,
			ToolsetObjects,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				FToolArgs Reader(Args);
				int32 TopN = 25;
				Reader.Int(TEXT("top_n"), TopN);

				FString SortBy;
				Reader.String(TEXT("sort_by"), SortBy);

				FString NameFilter;
				Reader.String(TEXT("filter"), NameFilter);
				if (Reader.HasError())
				{
					return Reader.Error();
				}
				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}

				bool bIsError = false;
				const FString ResultText = McpTools::TraceObjectClasses(*Context.Session, TopN, SortBy, NameFilter, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("top_n"), MakeIntegerProp(TEXT("Number of objects to return (default 25). Pass 0 for all.")));
		Props->SetObjectField(TEXT("sort_by"), MakeStringProp(TEXT("Sort field: system_bytes (default) or video_bytes.")));
		Props->SetObjectField(TEXT("class_filter"), MakeStringProp(TEXT("Case-sensitive substring match on the class name, e.g. Texture2D or SkeletalMesh.")));
		Props->SetObjectField(TEXT("name_filter"), MakeStringProp(TEXT("Case-sensitive substring match on the object name or its package path.")));
		Register(
			"trace_object_instances",
			TEXT("Named individual objects that account for memory, ranked, with class and package path. Use this to tell the user which specific asset is expensive rather than only which class is. Only objects the snapshot attributes memory to are listed, so a class or asset missing here is one the snapshot did not attribute memory to -- not one that uses none; say so rather than reporting it as cheap. package_path is often empty, in which case report the name alone rather than inventing a path. system_bytes and video_bytes are the object's own sizes; inclusive_system_bytes and inclusive_video_bytes add the objects outered to it, not the assets it references. An object in several snapshots is listed once per snapshot. Requires trace_open with include_objects=true."),
			MakeSchema(Props),
			EMcpToolAccessMode::Read,
			ToolsetObjects,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				FToolArgs Reader(Args);
				int32 TopN = 25;
				Reader.Int(TEXT("top_n"), TopN);

				FString SortBy;
				Reader.String(TEXT("sort_by"), SortBy);

				FString ClassFilter;
				Reader.String(TEXT("class_filter"), ClassFilter);

				FString NameFilter;
				Reader.String(TEXT("name_filter"), NameFilter);
				if (Reader.HasError())
				{
					return Reader.Error();
				}
				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}

				bool bIsError = false;
				const FString ResultText = McpTools::TraceObjectInstances(*Context.Session, TopN, SortBy, ClassFilter, NameFilter, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("owner_prefix"), MakeStringProp(TEXT("Mount of the island's packages, e.g. /d6fd974d-ac37-4e30-a695-2acc28f39e54/. With it, the result splits the reachable objects into the island's content, what only that content holds, and what is held anyway.")));
		Props->SetObjectField(TEXT("top_n"), MakeIntegerProp(TEXT("Entries per top list (default 15).")));
		Props->SetObjectField(TEXT("include_owned"), MakeBoolProp(TEXT("Also count as content the actors whose Owner or Instigator chain reaches the content, such as what its devices spawn (default true, as Object Insights does).")));
		Props->SetObjectField(TEXT("include_external"), MakeBoolProp(TEXT("Include FGCObjects (engine systems that hold objects, such as the asset manager's streaming) in top_retaining_all (default true).")));
		Register(
			"trace_object_liveness",
			TEXT("What keeps the last snapshot's objects alive, from the references traced with it (obj.TraceSnapshot refs, or Include References in the editor). Reports the roots (root set, refcounts, objects being loaded, FGCObjects), permanent objects (never freed), objects garbage collection would free now (unreachable_pending_gc), and, with owner_prefix, the island's content (assets under the mount, its placed actors, objects of classes it defines), held_only_by_content (objects nothing else holds, freed with the content) and held_anyway; content_rule_resolved is false when no package is under the prefix. Sizes are exclusive estimates, so buckets add up without double counting. top_retaining_* rank by retained size: what would be freed if only that object went away (dominator tree; clusters count as one). Requires trace_open with include_objects=true."),
			MakeSchema(Props),
			EMcpToolAccessMode::Read,
			ToolsetObjects,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				FToolArgs Reader(Args);
				FString OwnerPrefix;
				Reader.String(TEXT("owner_prefix"), OwnerPrefix);
				int32 TopN = 15;
				Reader.Int(TEXT("top_n"), TopN);
				bool bIncludeOwned = true;
				Reader.Bool(TEXT("include_owned"), bIncludeOwned);
				bool bIncludeExternal = true;
				Reader.Bool(TEXT("include_external"), bIncludeExternal);
				if (Reader.HasError())
				{
					return Reader.Error();
				}
				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}
				bool bIsError = false;
				const FString ResultText = McpTools::TraceObjectLiveness(*Context.Session, OwnerPrefix, TopN, bIncludeOwned, bIncludeExternal, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("object"), MakeStringProp(TEXT("Object name (case-insensitive, e.g. SM_Crate) or full path (/Game/Props/SM_Crate.SM_Crate). Up to 5 matches are reported.")));
		Props->SetObjectField(TEXT("top_n"), MakeIntegerProp(TEXT("Referencers and references listed per match (default 20).")));
		Register(
			"trace_object_references",
			TEXT("Why an object is in memory: its referencers and references with the member holding each one (or AddReferencedObjects, Class, Outer), its retained size (freed if only it went away; a cluster's total is on its root, which cluster_root names for the cluster's other objects, and they show 0), and a shortest chain from a root. Needs a snapshot with references (obj.TraceSnapshot refs, or Include References in the editor). Requires trace_open with include_objects=true."),
			MakeSchema(Props, RequiredList({ TEXT("object") })),
			EMcpToolAccessMode::Read,
			ToolsetObjects,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				FToolArgs Reader(Args);
				FString ObjectQuery;
				Reader.String(TEXT("object"), ObjectQuery);
				int32 TopN = 20;
				Reader.Int(TEXT("top_n"), TopN);
				if (Reader.HasError())
				{
					return Reader.Error();
				}
				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}
				bool bIsError = false;
				const FString ResultText = McpTools::TraceObjectReferences(*Context.Session, ObjectQuery, TopN, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("path_filter"), MakeStringProp(TEXT("Case-sensitive substring of the object path to remove, e.g. a package path or an actor name. Separate several with | to remove objects matching any of them.")));
		Props->SetObjectField(TEXT("class_filter"), MakeStringProp(TEXT("Case-sensitive substring of the class name to remove.")));
		Props->SetObjectField(TEXT("include_owned"), MakeBoolProp(TEXT("Also remove the actors whose Owner or Instigator chain reaches the selection, as removing a spawner device removes what it spawned (default true, as Object Insights does).")));
		Props->SetObjectField(TEXT("include_inners"), MakeBoolProp(TEXT("Also remove the objects outered to the selected ones, as deleting an actor or asset does (default true).")));
		Props->SetObjectField(TEXT("top_n"), MakeIntegerProp(TEXT("Entries per top list (default 15).")));
		Register(
			"trace_object_whatif",
			TEXT("Memory that would be freed if the selected objects went away: everything that is reachable now and not reachable once they are gone, as garbage collection decides it from the snapshot's traced references. Selects objects whose path contains path_filter and whose class contains class_filter. Use it to predict what deleting a set of actors (e.g. every SM_Bush actor) or an asset would save; a shared asset is freed only when every holder is selected. still_loaded lists what the removed objects use that stays loaded, and what keeps each. referencers_skipped and references_to_untraced_objects count the references the trace left out: above 0, freed can include objects that one of them keeps loaded. Needs a snapshot with references (obj.TraceSnapshot refs, or Include References in the editor). Requires trace_open with include_objects=true."),
			MakeSchema(Props),
			EMcpToolAccessMode::Read,
			ToolsetObjects,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				FToolArgs Reader(Args);
				FString PathFilter;
				Reader.String(TEXT("path_filter"), PathFilter);
				FString ClassFilter;
				Reader.String(TEXT("class_filter"), ClassFilter);
				bool bIncludeInners = true;
				Reader.Bool(TEXT("include_inners"), bIncludeInners);
				bool bIncludeOwned = true;
				Reader.Bool(TEXT("include_owned"), bIncludeOwned);
				int32 TopN = 15;
				Reader.Int(TEXT("top_n"), TopN);
				if (Reader.HasError())
				{
					return Reader.Error();
				}
				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}
				bool bIsError = false;
				const FString ResultText = McpTools::TraceObjectWhatIf(*Context.Session, PathFilter, ClassFilter,
					(bIncludeInners ? TraceServices::EObjectWhatIfFlags::IncludeInners : TraceServices::EObjectWhatIfFlags::None) | (bIncludeOwned ? TraceServices::EObjectWhatIfFlags::IncludeOwned : TraceServices::EObjectWhatIfFlags::None),
					TopN, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("output_path"), MakeStringProp(TEXT("CSV file to write.")));
		Props->SetObjectField(TEXT("owner_prefix"), MakeStringProp(TEXT("Mount of the island's packages, for the content and liveness columns (optional).")));
		Register(
			"trace_object_export",
			TEXT("Writes one CSV row per object of the last snapshot: id, full path, class, outer id, package, exclusive and inclusive sizes, permanent, actor and content flags, and, for a snapshot with references, liveness (permanent, unreachable, content, held_only_by_content, held) and retained sizes (a cluster's total on its root, 0 on its other objects). Path, class and package are quoted, with quotes doubled. Use it to join snapshots by path, for example an island against an empty island. Overwrites output_path, except a trace file. Requires trace_open with include_objects=true."),
			MakeSchema(Props, RequiredList({ TEXT("output_path") })),
			EMcpToolAccessMode::Execute,
			ToolsetObjects,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				FToolArgs Reader(Args);
				FString OutputPath;
				Reader.String(TEXT("output_path"), OutputPath);
				FString OwnerPrefix;
				Reader.String(TEXT("owner_prefix"), OwnerPrefix);
				if (Reader.HasError())
				{
					return Reader.Error();
				}
				if (Context.Session == nullptr || !Context.Session->IsLoaded())
				{
					return NoTraceLoaded(Context);
				}
				FString ExportError;
				if (!McpTools::CanTraceObjectExport(*Context.Session, ExportError))
				{
					return FMcpToolResult::MakeResult(ExportError, true);
				}
				TUniquePtr<IFileHandle> OutputFile;
				if (TOptional<FMcpToolResult> Error = OpenExportOutputFile(OutputPath, TEXT("output_path"), OutputFile))
				{
					return MoveTemp(*Error);
				}
				bool bIsError = false;
				const FString ResultText = McpTools::TraceObjectExport(*Context.Session, OutputPath, MoveTemp(OutputFile), OwnerPrefix, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("snapshot_id"), MakeIntegerProp(TEXT("Snapshot to report, as listed in snapshot_id of a previous result (ids start at 0). Omit or pass a negative number for every snapshot. A value that isn't a whole number is an invalid-params error; an id the trace doesn't have fails with the trace's snapshot ids.")));
		Props->SetObjectField(TEXT("filter"), MakeStringProp(TEXT("Case-insensitive substring match on the metric name, e.g. GPU. or TextureStreaming.")));
		Register(
			"trace_object_metrics",
			TEXT("A memory snapshot's metrics, as the editor's Snapshot Metrics window shows them: the values traced with the snapshot (process and GPU memory, texture streaming, RHI, world, quality settings, device and build identity), each with name, value and unit, plus the Snapshot.* values computed from the snapshot's objects (object count, capture time, estimated object memory). A value is a plain number (bytes in bytes, seconds in seconds), the index of an enum, or a string for unit text. Labels, descriptions and enum value names are in display_info, once per metric, when available. Snapshot.Estimated* is the objects' estimated memory, not process memory: compare it with Process.UsedPhysical and GPU.LocalUsed. collection_status is found, none (the runtime traced no metrics with the snapshot) or not_found (its collection was cut short); without a collection only the Snapshot.* values are listed. Requires trace_open with include_objects=true."),
			MakeSchema(Props),
			EMcpToolAccessMode::Read,
			ToolsetObjects,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				// Not TryGetNumberField: the JSON getters turn a string into 0, a bool into 0 or 1 and round a fraction,
				// each picking a real snapshot.
				TOptional<uint32> SnapshotId;
				const TSharedPtr<FJsonValue> SnapshotIdValue = Args->TryGetField(TEXT("snapshot_id"));
				if (SnapshotIdValue.IsValid() && SnapshotIdValue->Type != EJson::Null)
				{
					double RequestedSnapshotId = 0.0;
					const bool bIsWholeNumber = SnapshotIdValue->Type == EJson::Number
						&& SnapshotIdValue->TryGetNumber(RequestedSnapshotId)
						&& FMath::IsFinite(RequestedSnapshotId)
						&& RequestedSnapshotId == FMath::FloorToDouble(RequestedSnapshotId);
					if (!bIsWholeNumber)
					{
						return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: snapshot_id must be a whole number"));
					}
					if (RequestedSnapshotId >= 0.0)
					{
						// Ids are array indices, so MAX_uint32 is past every real one and fails with the trace's ids.
						SnapshotId = uint32(FMath::Min(RequestedSnapshotId, double(MAX_uint32)));
					}
				}

				// Not TryGetStringField either: it reads true as the filter "true" and an array as no filter.
				FString Filter;
				const TSharedPtr<FJsonValue> FilterValue = Args->TryGetField(TEXT("filter"));
				if (FilterValue.IsValid() && FilterValue->Type != EJson::Null
					&& (FilterValue->Type != EJson::String || !FilterValue->TryGetString(Filter)))
				{
					return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: filter must be a string"));
				}

				if (Context.Session == nullptr)
				{
					return NoTraceLoaded(Context);
				}

				bool bIsError = false;
				const FString ResultText = McpTools::TraceObjectMetrics(*Context.Session, SnapshotId, Filter, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	{
		Register(
			"trace_close",
			TEXT("Free a loaded trace and the memory it holds: this conversation's current trace, or the trace session_id names. Afterwards the trace tools report that no trace is loaded, until the next trace_open. Returns the closed file, its session_id, and the server process's resident memory before and after (in a server shared by several chats, it includes their traces). With no trace to close it succeeds and says so."),
			MakeSchema(MakeShared<FJsonObject>()),
			EMcpToolAccessMode::Write,
			ToolsetSession,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>&) -> FMcpToolResult
			{
				const FString SessionId = Context.SessionId;
				const FString ResultText = McpTools::TraceClose(Context.Session, SessionId,
					[&Context, &SessionId]() { Context.CloseSession(SessionId); });
				return FMcpToolResult::MakeResult(ResultText, /*bIsError=*/false);
			});
	}

	{
		Register(
			"server_info",
			TEXT("Return the server's version and build (changelist, branch, configuration, executable path and modification time), its process (mode: single-process, or daemon when one server is shared by the user's chats; process id; resident memory used and peak; number of loaded traces), and the trace this conversation's calls work on by default, or the one session_id names (session_id and file; null without one)."),
			MakeSchema(MakeShared<FJsonObject>()),
			EMcpToolAccessMode::Read,
			ToolsetSession,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>&) -> FMcpToolResult
			{
				const TCHAR* ModeName = Context.ServerMode == EMcpServerMode::Daemon ? TEXT("daemon") : TEXT("single-process");
				const FString ResultText = McpTools::ServerInfo(
					Context.Session, Context.SessionId, ModeName, Context.NumLoadedSessions);
				return FMcpToolResult::MakeResult(ResultText, /*bIsError=*/false);
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("all_workspaces"), MakeBoolProp(TEXT("List the loaded traces of every workspace, not only this one's. Default false.")));
		Register(
			"trace_sessions",
			TEXT("List the loaded traces: session_id, file, which one is this conversation's current trace, the workspace that opened it, how long ago, the analysis options it was opened with, and its coverage. Pass a session_id to any trace tool to work on that trace instead of the current one. By default the traces of this workspace (the project the MCP client runs in); all_workspaces=true lists every chat's."),
			MakeSchema(Props),
			EMcpToolAccessMode::Read,
			ToolsetSession,
			[](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				FToolArgs Reader(Args);
				bool bAllWorkspaces = false;
				Reader.Bool(TEXT("all_workspaces"), bAllWorkspaces);
				if (Reader.HasError())
				{
					return Reader.Error();
				}
				const FString ResultText = McpTools::TraceSessions(
					Context.ListSessions(bAllWorkspaces), Context.WorkspaceKey, bAllWorkspaces);
				return FMcpToolResult::MakeResult(ResultText, /*bIsError=*/false);
			});
	}

	// Live trace control over MessageBus, hosted in the daemon (LiveTrace.h). The arguments are checked by JSON type first,
	// so a malformed call is a protocol error in either server mode; a valid call in the single-process server is a tool
	// error that says to use the daemon.
	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("wait_s"), MakeNumberProp(TEXT("How long to ask, in seconds: 0 to 30, default 2. 0 lists the processes already known without asking again.")));
		Props->SetObjectField(TEXT("instance_id"), MakeStringProp(TEXT("List only the process with this instance id: the GUID it was started with as -InstanceId=, or one trace_targets returned.")));
		Props->SetObjectField(TEXT("pid"), MakeIntegerProp(TEXT("List only the process with this process id on this computer.")));
		Register(
			"trace_targets",
			TEXT("List the running Unreal processes that answer trace control on MessageBus (editors by default, game clients started with -messaging): instance_id; once the process's session service has answered, its process id, instance name, platform and instance type; and trace state (tracing or not, endpoint, tail size). To work with a client you launch yourself, start it with -messaging and -InstanceId=<a new GUID>, and the trace arguments it needs (-trace=<channels>, an absolute -tracefile=<path> for a trace from startup, -tracetailmb=<MB> for recent history), then pass that instance_id or its pid. Asks for about wait_s seconds, resending each second, since the first requests from a fresh server are often lost; with instance_id or pid it returns as soon as that process has answered. Lists the processes that answered in the last 30 s. Needs the daemon (-mcp-proxy)."),
			MakeSchema(Props),
			EMcpToolAccessMode::Read,
			ToolsetLive,
			[](FMcpToolContext&, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				UE::InsightsMCP::LiveTrace::FTargetsRequest Request;
				for (const TPair<FJsonObject::FStringType, TSharedPtr<FJsonValue>>& Arg : Args->Values)
				{
					const TSharedPtr<FJsonValue>& Value = Arg.Value;
					if (MakeStringView(Arg.Key).Equals(TEXT("wait_s"), ESearchCase::IgnoreCase))
					{
						if (ReadWaitSeconds(Value, Request.WaitSeconds) != EArgRead::Valid)
						{
							return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: wait_s must be a number of seconds from 0 to 30"));
						}
					}
					else if (MakeStringView(Arg.Key).Equals(TEXT("instance_id"), ESearchCase::IgnoreCase))
					{
						if (ReadInstanceId(Value, Request.InstanceId) != EArgRead::Valid)
						{
							return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: instance_id must be an instance id (a non-zero GUID)"));
						}
					}
					else if (MakeStringView(Arg.Key).Equals(TEXT("pid"), ESearchCase::IgnoreCase))
					{
						if (ReadIntValue(Value, Request.ProcessId) != EArgRead::Valid || Request.ProcessId <= 0)
						{
							return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: pid must be a positive integer"));
						}
					}
					else
					{
						return FMcpToolResult::MakeProtocolError(-32602,
							FString::Printf(TEXT("Invalid params: unknown argument '%s'"), *Arg.Key));
					}
				}
				bool bIsError = false;
				const FString ResultText = UE::InsightsMCP::LiveTrace::Targets(Request, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("instance_id"), MakeStringProp(TEXT("The process's instance id, from trace_targets.")));
		Props->SetObjectField(TEXT("wait_s"), MakeNumberProp(TEXT("How long to wait for its answer, in seconds: 0 to 30, default 2.")));
		Register(
			"trace_target_status",
			TEXT("Return one process's full trace status, requested afresh: trace system status, tracing or paused, endpoint (for a file trace, the file), trace guid, settings (tail size, channel presets, capabilities), every channel (name, description, enabled, read-only: a read-only channel can only be set on the command line) and stats (bytes sent and traced, TraceLog memory). An error when the process does not answer within wait_s. Needs the daemon (-mcp-proxy)."),
			MakeSchema(Props, RequiredList({ TEXT("instance_id") })),
			EMcpToolAccessMode::Read,
			ToolsetLive,
			[](FMcpToolContext&, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				FString InstanceId;
				double WaitSeconds = 2.0;
				for (const TPair<FJsonObject::FStringType, TSharedPtr<FJsonValue>>& Arg : Args->Values)
				{
					const TSharedPtr<FJsonValue>& Value = Arg.Value;
					if (MakeStringView(Arg.Key).Equals(TEXT("instance_id"), ESearchCase::IgnoreCase))
					{
						if (ReadInstanceId(Value, InstanceId) != EArgRead::Valid)
						{
							return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: instance_id must be an instance id (a non-zero GUID)"));
						}
					}
					else if (MakeStringView(Arg.Key).Equals(TEXT("wait_s"), ESearchCase::IgnoreCase))
					{
						if (ReadWaitSeconds(Value, WaitSeconds) != EArgRead::Valid)
						{
							return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: wait_s must be a number of seconds from 0 to 30"));
						}
					}
					else
					{
						return FMcpToolResult::MakeProtocolError(-32602,
							FString::Printf(TEXT("Invalid params: unknown argument '%s'"), *Arg.Key));
					}
				}
				if (InstanceId.IsEmpty())
				{
					return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: instance_id is required"));
				}
				bool bIsError = false;
				const FString ResultText = UE::InsightsMCP::LiveTrace::TargetStatus(InstanceId, WaitSeconds, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	// The control tools: each confirms its command through the process's status, since the trace control messages have
	// no replies of their own (LiveTrace.h). A wait_s covers the answer and, again, the confirmation.
	const TCHAR* const InstanceIdDescription = TEXT("The process's instance id, from trace_targets.");
	const TCHAR* const ControlWaitDescription = TEXT("How long to wait at each step, in seconds: above 0, up to 30, default 5. The steps are the process's answer and its confirmation of the command; trace_stop also waits for the channels it turns off and for the trace file.");
	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("instance_id"), MakeStringProp(InstanceIdDescription));
		Props->SetObjectField(TEXT("destination"), MakeEnumStringProp(TEXT("Where the trace goes: file (a file on the target's machine, named by path), host (a trace server, named by host), or recorder (this server's recorder, which writes the trace to a file on this computer; for a process on another computer only when the user has allowed it with UNREAL_INSIGHTS_MCP_ALLOW_REMOTE_RECORDING)."), { TEXT("file"), TEXT("host"), TEXT("recorder") }));
		Props->SetObjectField(TEXT("path"), MakeStringProp(TEXT("With destination file (required): the file's path on the target's machine. It names a file, with a name before its extension, not a folder. A relative path goes under the target's Profiling folder (on a Windows target, so does a path that starts with a single slash), and the extension becomes .utrace. For a process on this computer, trace_stop can open the trace. With destination recorder (optional): the file's path on this computer; a relative path goes under the Recordings folder of the server's state directory, and the extension becomes .utrace. Default: a name made of the time and the process's instance name, in that folder.")));
		Props->SetObjectField(TEXT("truncate"), MakeBoolProp(TEXT("With destination file or recorder: overwrite an existing file. Default false: the start fails when the file exists. Once a process has been told to overwrite (here, or by its -tracefiletrunc argument), it keeps overwriting its trace files: the runtime never turns it off again.")));
		Props->SetObjectField(TEXT("host"), MakeStringProp(TEXT("With destination host: host[:port] of a trace server, such as UnrealTraceServer, as the target reaches it; port 1981 by default. 127.0.0.1 is the target's own machine.")));
		Props->SetObjectField(TEXT("channels"), MakeStringArrayProp(TEXT("Channel and preset names (trace_target_status lists them), in any case, to enable in addition to those already on; unknown and read-only names are reported. Default: none, so the trace records the channels already enabled.")));
		Props->SetObjectField(TEXT("include_history"), MakeBoolProp(TEXT("Send the target's recent history (its tail buffer) first. Default false: the trace starts at the call.")));
		Props->SetObjectField(TEXT("wait_s"), MakeNumberProp(ControlWaitDescription));
		Register(
			"trace_start",
			TEXT("Start a trace on a running process that is not tracing, to the destination given: a file on the target's machine (destination file, with path), a trace server (destination host, with host), or this server's recorder (destination recorder), which writes what the process sends to a file on this computer: for a process on this computer it listens on 127.0.0.1 only. A process on another computer is refused unless the user has set UNREAL_INSIGHTS_MCP_ALLOW_REMOTE_RECORDING=1 in the server's environment, since the recorder then listens on every interface, on a port from 1986 to 2001 that that computer must be able to reach, and takes the first connection from any computer. channels turns channels or presets on for it; the result lists the channels the start turned on (newly_enabled_channels), which stay on after the trace stops unless trace_stop's disable_channels turns them off. Refuses a process that is already tracing: trace_stop ends that trace. Returns the endpoint (for a file, the path the target writes; for the recorder, the address the process sends to), the trace guid, and for the recorder its file and state. Needs the daemon (-mcp-proxy)."),
			MakeSchema(Props, RequiredList({ TEXT("instance_id"), TEXT("destination") })),
			EMcpToolAccessMode::Execute,
			ToolsetLive,
			[](FMcpToolContext&, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				UE::InsightsMCP::LiveTrace::FStartRequest Request;
				FString Destination;
				bool bHasTruncate = false;
				for (const TPair<FJsonObject::FStringType, TSharedPtr<FJsonValue>>& Arg : Args->Values)
				{
					const FStringView Key = MakeStringView(Arg.Key);
					const TSharedPtr<FJsonValue>& Value = Arg.Value;
					FString Invalid;
					if (ReadLiveControlArg(Key, Value, Request.InstanceId, Request.WaitSeconds, Invalid))
					{
						if (!Invalid.IsEmpty())
						{
							return FMcpToolResult::MakeProtocolError(-32602, Invalid);
						}
					}
					else if (Key.Equals(TEXT("destination"), ESearchCase::IgnoreCase))
					{
						if (ReadNonEmptyString(Value, Destination) != EArgRead::Valid ||
							!(Destination.Equals(TEXT("file"), ESearchCase::IgnoreCase) ||
							  Destination.Equals(TEXT("host"), ESearchCase::IgnoreCase) ||
							  Destination.Equals(TEXT("recorder"), ESearchCase::IgnoreCase)))
						{
							return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: destination must be file, host or recorder"));
						}
					}
					else if (Key.Equals(TEXT("path"), ESearchCase::IgnoreCase))
					{
						ReadNonEmptyString(Value, Request.Path);
						if (const FString PathError = CheckTraceFilePath(Request.Path); !PathError.IsEmpty())
						{
							return FMcpToolResult::MakeProtocolError(-32602, PathError);
						}
					}
					else if (Key.Equals(TEXT("host"), ESearchCase::IgnoreCase))
					{
						if (ReadNonEmptyString(Value, Request.Host) != EArgRead::Valid)
						{
							return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: host must be a non-empty string"));
						}
					}
					else if (Key.Equals(TEXT("truncate"), ESearchCase::IgnoreCase))
					{
						if (ReadBoolValue(Value, Request.bTruncate) != EArgRead::Valid)
						{
							return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: truncate must be true or false"));
						}
						bHasTruncate = true;
					}
					else if (Key.Equals(TEXT("channels"), ESearchCase::IgnoreCase))
					{
						if (ReadChannelNames(Value, Request.Channels) != EArgRead::Valid)
						{
							return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: channels must be an array of channel or preset names"));
						}
					}
					else if (Key.Equals(TEXT("include_history"), ESearchCase::IgnoreCase))
					{
						if (ReadBoolValue(Value, Request.bIncludeHistory) != EArgRead::Valid)
						{
							return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: include_history must be true or false"));
						}
					}
					else
					{
						return FMcpToolResult::MakeProtocolError(-32602,
							FString::Printf(TEXT("Invalid params: unknown argument '%s'"), *Arg.Key));
					}
				}
				if (Request.InstanceId.IsEmpty())
				{
					return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: instance_id is required"));
				}
				if (Destination.IsEmpty())
				{
					return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: destination is required: file, host or recorder"));
				}
				if (Destination.Equals(TEXT("file"), ESearchCase::IgnoreCase))
				{
					Request.Destination = UE::InsightsMCP::LiveTrace::EDestination::File;
					if (Request.Path.IsEmpty())
					{
						return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: path is required with destination file"));
					}
					if (!Request.Host.IsEmpty())
					{
						return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: host goes with destination host, not file"));
					}
				}
				else if (Destination.Equals(TEXT("recorder"), ESearchCase::IgnoreCase))
				{
					Request.Destination = UE::InsightsMCP::LiveTrace::EDestination::Recorder;
					if (!Request.Host.IsEmpty())
					{
						return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: host goes with destination host, not recorder"));
					}
					if (const FString PathError = CheckRecordingsPath(Request.Path, TEXT("with destination recorder")); !PathError.IsEmpty())
					{
						return FMcpToolResult::MakeProtocolError(-32602, PathError);
					}
				}
				else
				{
					Request.Destination = UE::InsightsMCP::LiveTrace::EDestination::Host;
					if (Request.Host.IsEmpty())
					{
						return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: host is required with destination host"));
					}
					if (!Request.Path.IsEmpty())
					{
						return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: path goes with destination file or recorder, not host"));
					}
					if (bHasTruncate)
					{
						return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: truncate goes with destination file or recorder, not host"));
					}
				}
				bool bIsError = false;
				const FString ResultText = UE::InsightsMCP::LiveTrace::Start(Request, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("instance_id"), MakeStringProp(InstanceIdDescription));
		Props->SetObjectField(TEXT("disable_channels"), MakeStringArrayProp(TEXT("Channels to turn off once the trace has stopped, for example trace_start's newly_enabled_channels. Default: none; no channel is turned off otherwise.")));
		Props->SetObjectField(TEXT("auto_open"), MakeBoolProp(TEXT("Load the trace once it has stopped, as trace_open does: a file trace of a process on this computer, or on a network path; a trace sent to an UnrealTraceServer on this computer, found in its store (on store_port) by the trace's guid; or the file of this server's recorder. Default false.")));
		Props->SetObjectField(TEXT("open_options"), MakeAnyObjectProp(TEXT("With auto_open: trace_open's options, checked before the stop, for example {\"include_memory\": true}; file_path is the trace's.")));
		Props->SetObjectField(TEXT("store_port"), MakeIntegerProp(TEXT("With auto_open, for a trace sent to an UnrealTraceServer: the port its store answers on, for a server set to another store port (StorePort in its Settings.ini, or --port). Default 1989.")));
		Props->SetObjectField(TEXT("wait_s"), MakeNumberProp(ControlWaitDescription));
		Register(
			"trace_stop",
			TEXT("Stop a running process's trace, however it started: launch arguments (-tracefile, -tracehost), trace_start, a console command (Trace.Start, Trace.File, Trace.Send) or Unreal Insights. The process keeps running. Returns where the trace went (destination file, host, or recorder for this server's recorder, and the endpoint) and whether the process runs on this computer; for the recorder, it waits for the recorder to close its file and returns the file, its state and size. disable_channels turns channels off afterwards, and auto_open loads a file trace of a process on this computer (or on a network path), a trace sent to an UnrealTraceServer on this computer (it waits for the server to close the trace's file, and returns the store's trace under store), or the recorder's file, returning its session_id and trace_open summary under opened (or why not, under open_error). Stopping a paused trace leaves the paused channels off, since the runtime forgets them; the result warns. An error when the process is not tracing. Needs the daemon (-mcp-proxy)."),
			MakeSchema(Props, RequiredList({ TEXT("instance_id") })),
			EMcpToolAccessMode::Execute,
			ToolsetLive,
			[this](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				UE::InsightsMCP::LiveTrace::FStopRequest Request;
				bool bAutoOpen = false;
				bool bStorePortGiven = false;
				TSharedPtr<FJsonObject> OpenOptions;
				for (const TPair<FJsonObject::FStringType, TSharedPtr<FJsonValue>>& Arg : Args->Values)
				{
					const FStringView Key = MakeStringView(Arg.Key);
					const TSharedPtr<FJsonValue>& Value = Arg.Value;
					FString Invalid;
					if (ReadLiveControlArg(Key, Value, Request.InstanceId, Request.WaitSeconds, Invalid))
					{
						if (!Invalid.IsEmpty())
						{
							return FMcpToolResult::MakeProtocolError(-32602, Invalid);
						}
					}
					else if (Key.Equals(TEXT("disable_channels"), ESearchCase::IgnoreCase))
					{
						if (ReadChannelNames(Value, Request.DisableChannels) != EArgRead::Valid)
						{
							return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: disable_channels must be an array of channel names"));
						}
					}
					else if (Key.Equals(TEXT("auto_open"), ESearchCase::IgnoreCase))
					{
						if (ReadBoolValue(Value, bAutoOpen) != EArgRead::Valid)
						{
							return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: auto_open must be true or false"));
						}
					}
					else if (Key.Equals(TEXT("open_options"), ESearchCase::IgnoreCase))
					{
						if (const FString OptionsError = ReadOpenOptions(Value, OpenOptions); !OptionsError.IsEmpty())
						{
							return FMcpToolResult::MakeProtocolError(-32602, OptionsError);
						}
					}
					else if (Key.Equals(TEXT("store_port"), ESearchCase::IgnoreCase))
					{
						int32 Port = 0;
						if (ReadIntValue(Value, Port) != EArgRead::Valid || Port < 1 || Port > 65535)
						{
							return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: store_port must be a port number, from 1 to 65535"));
						}
						Request.StorePort = static_cast<uint16>(Port);
						bStorePortGiven = true;
					}
					else
					{
						return FMcpToolResult::MakeProtocolError(-32602,
							FString::Printf(TEXT("Invalid params: unknown argument '%s'"), *Arg.Key));
					}
				}
				if (Request.InstanceId.IsEmpty())
				{
					return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: instance_id is required"));
				}
				if (OpenOptions.IsValid() && !bAutoOpen)
				{
					return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: open_options goes with auto_open"));
				}
				if (bStorePortGiven && !bAutoOpen)
				{
					return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: store_port goes with auto_open"));
				}
				if (OpenOptions.IsValid())
				{
					if (const FString OptionsError = CheckOpenOptions(*this, *OpenOptions); !OptionsError.IsEmpty())
					{
						return FMcpToolResult::MakeProtocolError(-32602, OptionsError);
					}
				}
				if (bAutoOpen)
				{
					Request.OpenTraceFile = MakeTraceOpener(*this, Context, OpenOptions);
				}
				bool bIsError = false;
				const FString ResultText = UE::InsightsMCP::LiveTrace::Stop(Request, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("instance_id"), MakeStringProp(InstanceIdDescription));
		Props->SetObjectField(TEXT("mode"), MakeEnumStringProp(TEXT("Where the snapshot goes: target_file, a file the process writes on this computer (a process on this computer only, since this server must find the file); store, the UnrealTraceServer on this computer, which this server starts when none runs and finds the snapshot in; auto (default), target_file for a process on this computer and store otherwise."),
			{ TEXT("auto"), TEXT("target_file"), TEXT("store") }));
		Props->SetObjectField(TEXT("path"), MakeStringProp(TEXT("With target_file (optional): the file's path on this computer, for a new file, in ASCII (the process takes the path as ASCII); a relative path goes under the Recordings folder of the server's state directory, and the extension becomes .utrace. Default: a name made of the time and the process's instance name, ending in _snapshot, in that folder. An error when mode auto picks store.")));
		Props->SetObjectField(TEXT("store_port"), MakeIntegerProp(TEXT("With store: the port the store on this computer answers on, for a server set to another store port (StorePort in its Settings.ini). Default 1989; a server is started only when none answers on it. An error when mode auto picks target_file.")));
		Props->SetObjectField(TEXT("auto_open"), MakeBoolProp(TEXT("Load the snapshot once it is written, as trace_open does. Default false.")));
		Props->SetObjectField(TEXT("open_options"), MakeAnyObjectProp(TEXT("With auto_open: trace_open's options, checked before the snapshot, for example {\"include_memory\": true}; file_path is the snapshot's.")));
		Props->SetObjectField(TEXT("wait_s"), MakeNumberProp(TEXT("How long to wait at each step, in seconds: above 0, up to 30, default 5. The steps are the process's answer, then the snapshot's file or its trace in the store; a trace server started for the snapshot gets 10 s more to start.")));
		Register(
			"trace_snapshot",
			TEXT("Take a snapshot of a running process's recent history: the tail its trace keeps (sized by -tracetailmb), which the process writes in one go to a new trace, whether or not it is tracing; a trace it runs goes on. With mode target_file (the default for a process on this computer) the process writes a file on this computer, in the Recordings folder of the server's state directory or at path; with mode store (the default for one on another computer) it sends the snapshot to the UnrealTraceServer on this computer, on port 1981, which this server starts when none runs, and finds it in its store. Returns the snapshot's file and size, and for store the store's trace; auto_open loads it, returning its session_id and trace_open summary under opened (or why not, under open_error). A snapshot holds the whole tail, and two snapshots share what their tails hold. The process tells nothing of its snapshot (protocol gap G9): a file counts as written once its size has held for 1 s, and a store trace once the store has closed it, so a snapshot the process stopped writing partway looks complete too. An error when the process keeps no tail (-tracetailmb=0). Needs the daemon (-mcp-proxy)."),
			MakeSchema(Props, RequiredList({ TEXT("instance_id") })),
			EMcpToolAccessMode::Execute,
			ToolsetLive,
			[this](FMcpToolContext& Context, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				UE::InsightsMCP::LiveTrace::FSnapshotRequest Request;
				FString Mode;
				bool bAutoOpen = false;
				TSharedPtr<FJsonObject> OpenOptions;
				for (const TPair<FJsonObject::FStringType, TSharedPtr<FJsonValue>>& Arg : Args->Values)
				{
					const FStringView Key = MakeStringView(Arg.Key);
					const TSharedPtr<FJsonValue>& Value = Arg.Value;
					FString Invalid;
					if (ReadLiveControlArg(Key, Value, Request.InstanceId, Request.WaitSeconds, Invalid))
					{
						if (!Invalid.IsEmpty())
						{
							return FMcpToolResult::MakeProtocolError(-32602, Invalid);
						}
					}
					else if (Key.Equals(TEXT("mode"), ESearchCase::IgnoreCase))
					{
						if (ReadNonEmptyString(Value, Mode) != EArgRead::Valid ||
							!(Mode.Equals(TEXT("auto"), ESearchCase::IgnoreCase) ||
							  Mode.Equals(TEXT("target_file"), ESearchCase::IgnoreCase) ||
							  Mode.Equals(TEXT("store"), ESearchCase::IgnoreCase)))
						{
							return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: mode must be auto, target_file or store"));
						}
					}
					else if (Key.Equals(TEXT("path"), ESearchCase::IgnoreCase))
					{
						ReadNonEmptyString(Value, Request.Path);
						if (const FString PathError = CheckTraceFilePath(Request.Path); !PathError.IsEmpty())
						{
							return FMcpToolResult::MakeProtocolError(-32602, PathError);
						}
					}
					else if (Key.Equals(TEXT("store_port"), ESearchCase::IgnoreCase))
					{
						int32 Port = 0;
						if (ReadIntValue(Value, Port) != EArgRead::Valid || Port < 1 || Port > 65535)
						{
							return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: store_port must be a port number, from 1 to 65535"));
						}
						Request.StorePort = static_cast<uint16>(Port);
						Request.bStorePortGiven = true;
					}
					else if (Key.Equals(TEXT("auto_open"), ESearchCase::IgnoreCase))
					{
						if (ReadBoolValue(Value, bAutoOpen) != EArgRead::Valid)
						{
							return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: auto_open must be true or false"));
						}
					}
					else if (Key.Equals(TEXT("open_options"), ESearchCase::IgnoreCase))
					{
						if (const FString OptionsError = ReadOpenOptions(Value, OpenOptions); !OptionsError.IsEmpty())
						{
							return FMcpToolResult::MakeProtocolError(-32602, OptionsError);
						}
					}
					else
					{
						return FMcpToolResult::MakeProtocolError(-32602,
							FString::Printf(TEXT("Invalid params: unknown argument '%s'"), *Arg.Key));
					}
				}
				if (Request.InstanceId.IsEmpty())
				{
					return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: instance_id is required"));
				}
				using UE::InsightsMCP::LiveTrace::ESnapshotMode;
				Request.Mode = Mode.Equals(TEXT("target_file"), ESearchCase::IgnoreCase) ? ESnapshotMode::TargetFile
					: Mode.Equals(TEXT("store"), ESearchCase::IgnoreCase) ? ESnapshotMode::Store : ESnapshotMode::Auto;
				if (!Request.Path.IsEmpty())
				{
					if (Request.Mode == ESnapshotMode::Store)
					{
						return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: path goes with mode target_file or auto, not store"));
					}
					if (const FString PathError = CheckRecordingsPath(Request.Path, TEXT("with trace_snapshot")); !PathError.IsEmpty())
					{
						return FMcpToolResult::MakeProtocolError(-32602, PathError);
					}
				}
				if (Request.bStorePortGiven && Request.Mode == ESnapshotMode::TargetFile)
				{
					return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: store_port goes with mode store or auto, not target_file"));
				}
				// Whichever mode auto picks, one of them would go unused.
				if (Request.bStorePortGiven && !Request.Path.IsEmpty())
				{
					return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: path goes with mode target_file and store_port with mode store, so mode auto takes one of them at most"));
				}
				if (OpenOptions.IsValid())
				{
					if (!bAutoOpen)
					{
						return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: open_options goes with auto_open"));
					}
					if (const FString OptionsError = CheckOpenOptions(*this, *OpenOptions); !OptionsError.IsEmpty())
					{
						return FMcpToolResult::MakeProtocolError(-32602, OptionsError);
					}
				}
				if (bAutoOpen)
				{
					Request.OpenTraceFile = MakeTraceOpener(*this, Context, OpenOptions);
				}
				bool bIsError = false;
				const FString ResultText = UE::InsightsMCP::LiveTrace::Snapshot(Request, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("instance_id"), MakeStringProp(InstanceIdDescription));
		Props->SetObjectField(TEXT("enable"), MakeStringArrayProp(TEXT("Channel or preset names to turn on.")));
		Props->SetObjectField(TEXT("disable"), MakeStringArrayProp(TEXT("Channel names to turn off.")));
		Props->SetObjectField(TEXT("wait_s"), MakeNumberProp(ControlWaitDescription));
		Register(
			"trace_channels",
			TEXT("Turn a running process's trace channels on or off by name, in any case (trace_target_status lists them); presets in enable are expanded. A read-only channel can only be set on the command line, and unknown and read-only names are reported, not sent. Returns the channels' state once the process confirms it. Needs the daemon (-mcp-proxy)."),
			MakeSchema(Props, RequiredList({ TEXT("instance_id") })),
			EMcpToolAccessMode::Execute,
			ToolsetLive,
			[](FMcpToolContext&, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				UE::InsightsMCP::LiveTrace::FChannelsRequest Request;
				for (const TPair<FJsonObject::FStringType, TSharedPtr<FJsonValue>>& Arg : Args->Values)
				{
					const FStringView Key = MakeStringView(Arg.Key);
					const TSharedPtr<FJsonValue>& Value = Arg.Value;
					FString Invalid;
					if (ReadLiveControlArg(Key, Value, Request.InstanceId, Request.WaitSeconds, Invalid))
					{
						if (!Invalid.IsEmpty())
						{
							return FMcpToolResult::MakeProtocolError(-32602, Invalid);
						}
					}
					else if (Key.Equals(TEXT("enable"), ESearchCase::IgnoreCase))
					{
						if (ReadChannelNames(Value, Request.Enable) != EArgRead::Valid)
						{
							return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: enable must be an array of channel or preset names"));
						}
					}
					else if (Key.Equals(TEXT("disable"), ESearchCase::IgnoreCase))
					{
						if (ReadChannelNames(Value, Request.Disable) != EArgRead::Valid)
						{
							return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: disable must be an array of channel names"));
						}
					}
					else
					{
						return FMcpToolResult::MakeProtocolError(-32602,
							FString::Printf(TEXT("Invalid params: unknown argument '%s'"), *Arg.Key));
					}
				}
				if (Request.InstanceId.IsEmpty())
				{
					return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: instance_id is required"));
				}
				if (Request.Enable.IsEmpty() && Request.Disable.IsEmpty())
				{
					return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: enable or disable must name a channel"));
				}
				for (const FString& Name : Request.Enable)
				{
					if (Request.Disable.ContainsByPredicate([&Name](const FString& Other) { return UE::InsightsMCP::LiveTrace::ControllerChannelKey(Other) == UE::InsightsMCP::LiveTrace::ControllerChannelKey(Name); }))
					{
						return FMcpToolResult::MakeProtocolError(-32602,
							FString::Printf(TEXT("Invalid params: '%s' is both in enable and in disable"), *Name));
					}
				}
				bool bIsError = false;
				const FString ResultText = UE::InsightsMCP::LiveTrace::SetChannels(Request, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	for (const bool bPause : { true, false })
	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("instance_id"), MakeStringProp(InstanceIdDescription));
		Props->SetObjectField(TEXT("wait_s"), MakeNumberProp(ControlWaitDescription));
		Register(
			bPause ? "trace_pause" : "trace_resume",
			bPause
				? TEXT("Pause a running process's trace: mutes every channel that is not read-only, until trace_resume turns the same channels back on. The trace connection stays open. Nothing is sent when the process is already paused, since a second pause would lose the channels to restore; an error when the process is not tracing. Needs the daemon (-mcp-proxy).")
				: TEXT("Resume a running process's tracing after trace_pause: turns the channels it muted back on. Nothing is sent when the process is not paused. Needs the daemon (-mcp-proxy)."),
			MakeSchema(Props, RequiredList({ TEXT("instance_id") })),
			EMcpToolAccessMode::Execute,
			ToolsetLive,
			[bPause](FMcpToolContext&, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				FString InstanceId;
				double WaitSeconds = 5.0;
				for (const TPair<FJsonObject::FStringType, TSharedPtr<FJsonValue>>& Arg : Args->Values)
				{
					FString Invalid;
					if (!ReadLiveControlArg(MakeStringView(Arg.Key), Arg.Value, InstanceId, WaitSeconds, Invalid))
					{
						return FMcpToolResult::MakeProtocolError(-32602,
							FString::Printf(TEXT("Invalid params: unknown argument '%s'"), *Arg.Key));
					}
					if (!Invalid.IsEmpty())
					{
						return FMcpToolResult::MakeProtocolError(-32602, Invalid);
					}
				}
				if (InstanceId.IsEmpty())
				{
					return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: instance_id is required"));
				}
				bool bIsError = false;
				const FString ResultText = UE::InsightsMCP::LiveTrace::PauseOrResume(InstanceId, bPause, WaitSeconds, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("instance_id"), MakeStringProp(InstanceIdDescription));
		Props->SetObjectField(TEXT("label"), MakeStringProp(TEXT("The bookmark's text, shown on the trace's timeline.")));
		Props->SetObjectField(TEXT("wait_s"), MakeNumberProp(TEXT("How long to wait for the process's answer before the bookmark is sent, in seconds: above 0, up to 30, default 5.")));
		Register(
			"trace_bookmark",
			TEXT("Add a bookmark to a running process's trace, to mark a moment (for example a repro step). No status shows a bookmark, so this returns once it is sent; it is recorded only while the bookmark channel is on, and the result warns when it is not. Needs the daemon (-mcp-proxy)."),
			MakeSchema(Props, RequiredList({ TEXT("instance_id"), TEXT("label") })),
			EMcpToolAccessMode::Execute,
			ToolsetLive,
			[](FMcpToolContext&, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				FString InstanceId;
				FString Label;
				double WaitSeconds = 5.0;
				for (const TPair<FJsonObject::FStringType, TSharedPtr<FJsonValue>>& Arg : Args->Values)
				{
					const FStringView Key = MakeStringView(Arg.Key);
					FString Invalid;
					if (ReadLiveControlArg(Key, Arg.Value, InstanceId, WaitSeconds, Invalid))
					{
						if (!Invalid.IsEmpty())
						{
							return FMcpToolResult::MakeProtocolError(-32602, Invalid);
						}
					}
					else if (Key.Equals(TEXT("label"), ESearchCase::IgnoreCase))
					{
						if (ReadNonEmptyString(Arg.Value, Label) != EArgRead::Valid)
						{
							return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: label must be a non-empty string"));
						}
					}
					else
					{
						return FMcpToolResult::MakeProtocolError(-32602,
							FString::Printf(TEXT("Invalid params: unknown argument '%s'"), *Arg.Key));
					}
				}
				if (InstanceId.IsEmpty() || Label.IsEmpty())
				{
					return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: instance_id and label are required"));
				}
				bool bIsError = false;
				const FString ResultText = UE::InsightsMCP::LiveTrace::Bookmark(InstanceId, Label, WaitSeconds, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	{
		TSharedRef<FJsonObject> Props = MakeShared<FJsonObject>();
		Props->SetObjectField(TEXT("instance_id"), MakeStringProp(InstanceIdDescription));
		Props->SetObjectField(TEXT("name"), MakeStringProp(TEXT("The screenshot's name in the trace.")));
		Props->SetObjectField(TEXT("show_ui"), MakeBoolProp(TEXT("Include the UI. Default false.")));
		Props->SetObjectField(TEXT("wait_s"), MakeNumberProp(TEXT("How long to wait for the process's answer before the request is sent, in seconds: above 0, up to 30, default 5.")));
		Register(
			"trace_screenshot",
			TEXT("Ask a running process to take a screenshot into its trace. Only a process built with screenshot tracing, with the screenshot channel on, records one, and a process that renders nothing (-nullrhi) takes none; this returns once the request is sent, and the result warns when the channel is off or missing. Needs the daemon (-mcp-proxy)."),
			MakeSchema(Props, RequiredList({ TEXT("instance_id"), TEXT("name") })),
			EMcpToolAccessMode::Execute,
			ToolsetLive,
			[](FMcpToolContext&, const TSharedRef<FJsonObject>& Args) -> FMcpToolResult
			{
				FString InstanceId;
				FString Name;
				bool bShowUI = false;
				double WaitSeconds = 5.0;
				for (const TPair<FJsonObject::FStringType, TSharedPtr<FJsonValue>>& Arg : Args->Values)
				{
					const FStringView Key = MakeStringView(Arg.Key);
					FString Invalid;
					if (ReadLiveControlArg(Key, Arg.Value, InstanceId, WaitSeconds, Invalid))
					{
						if (!Invalid.IsEmpty())
						{
							return FMcpToolResult::MakeProtocolError(-32602, Invalid);
						}
					}
					else if (Key.Equals(TEXT("name"), ESearchCase::IgnoreCase))
					{
						if (ReadNonEmptyString(Arg.Value, Name) != EArgRead::Valid)
						{
							return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: name must be a non-empty string"));
						}
					}
					else if (Key.Equals(TEXT("show_ui"), ESearchCase::IgnoreCase))
					{
						if (ReadBoolValue(Arg.Value, bShowUI) != EArgRead::Valid)
						{
							return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: show_ui must be true or false"));
						}
					}
					else
					{
						return FMcpToolResult::MakeProtocolError(-32602,
							FString::Printf(TEXT("Invalid params: unknown argument '%s'"), *Arg.Key));
					}
				}
				if (InstanceId.IsEmpty() || Name.IsEmpty())
				{
					return FMcpToolResult::MakeProtocolError(-32602, TEXT("Invalid params: instance_id and name are required"));
				}
				bool bIsError = false;
				const FString ResultText = UE::InsightsMCP::LiveTrace::Screenshot(InstanceId, Name, bShowUI, WaitSeconds, bIsError);
				return FMcpToolResult::MakeResult(ResultText, bIsError);
			});
	}

	// The protocol layer relies on trace_open being the only top-level tool; everything else is reached
	// through a toolset. Assert that shape here so a tool registered without a toolset fails at startup.
	checkf(GetTopLevelTools().Num() == 1, TEXT("Expected exactly one top-level tool"));
	check(GetTopLevelTools()[0]->GetName() == FName("trace_open"));
	check(GetTopLevelTools()[0]->GetAnnotations().AccessMode == EMcpToolAccessMode::Write);
}
