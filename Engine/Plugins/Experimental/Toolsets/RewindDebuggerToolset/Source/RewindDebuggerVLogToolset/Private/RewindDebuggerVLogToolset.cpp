// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// RewindDebuggerVLogToolset
#include "RewindDebuggerVLogToolset.h"

// Core
#include "HAL/IConsoleManager.h"
#include "Logging/LogVerbosity.h"
#include "Misc/Optional.h"

// Editor
#include "Editor.h"
#include "Subsystems/SubsystemCollection.h"
#include "ToolsetRegistry/ToolsetRegistrySubsystem.h"
#include "ToolsetRegistry/UToolsetRegistry.h"

// Engine
#include "VisualLogger/VisualLoggerTypes.h"

// GameplayInsights
#include "IGameplayProvider.h"

// Json
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"

// RewindDebuggerInterface
#include "IRewindDebugger.h"

// RewindDebuggerVLog
#include "IVisualLoggerProvider.h"

// TraceServices
#include "Common/ProviderLock.h"
#include "TraceServices/Containers/Timelines.h"
#include "TraceServices/Model/AnalysisSession.h"

DEFINE_LOG_CATEGORY_STATIC(LogRewindDebuggerVLogToolset, Log, All);

static bool bEnableRewindDebuggerVLogToolset = true;

static void OnEnableRewindDebuggerVLogToolsetChanged(IConsoleVariable* Variable)
{
	if (!GEditor)
	{
		return;
	}

	if (URewindDebuggerVLogToolset* Toolset = GEditor->GetEditorSubsystem<URewindDebuggerVLogToolset>())
	{
		Toolset->SetToolsetEnabled(Variable->GetBool());
	}
}

static FAutoConsoleVariableRef CVarEnableRewindDebuggerVLogToolset(
	TEXT("RewindDebuggerVLogToolset.Enable"),
	bEnableRewindDebuggerVLogToolset,
	TEXT("Enable or disable the RewindDebuggerVLog toolset registration. When disabled, the Rewind Debugger Visual Logger tools will not appear in the MCP tool list."),
	FConsoleVariableDelegate::CreateStatic(&OnEnableRewindDebuggerVLogToolsetChanged),
	ECVF_Default);

void URewindDebuggerVLogToolset::Initialize(FSubsystemCollectionBase& Collection)
{
	Super::Initialize(Collection);
	Collection.InitializeDependency<UToolsetRegistrySubsystem>();
	SetToolsetEnabled(bEnableRewindDebuggerVLogToolset);
}

void URewindDebuggerVLogToolset::Deinitialize()
{
	SetToolsetEnabled(false);
	Super::Deinitialize();
}

void URewindDebuggerVLogToolset::SetToolsetEnabled(bool bEnabled)
{
	// RegisterToolsetClass returns void and can bail without registering, so assuming success
	// here would latch the flag on and stop the guard below ever retrying.
	if (bEnabled && !bToolsetRegistered)
	{
		UToolsetRegistry::RegisterToolsetClass(URewindDebuggerVLogToolset::StaticClass());
		bToolsetRegistered = UToolsetRegistry::IsToolsetClassRegistered(
			URewindDebuggerVLogToolset::StaticClass());
	}
	else if (!bEnabled && bToolsetRegistered)
	{
		UToolsetRegistry::UnregisterToolsetClass(URewindDebuggerVLogToolset::StaticClass());
		bToolsetRegistered = UToolsetRegistry::IsToolsetClassRegistered(
			URewindDebuggerVLogToolset::StaticClass());
	}
}

static FString SerializeJsonObject(const TSharedRef<FJsonObject>& JsonObject)
{
	FString Output;
	TSharedRef<TJsonWriter<TCHAR, TPrettyJsonPrintPolicy<TCHAR>>> Writer =
		TJsonWriterFactory<TCHAR, TPrettyJsonPrintPolicy<TCHAR>>::Create(&Output);
	FJsonSerializer::Serialize(JsonObject, Writer);
	return Output;
}

// Mirrors FVisualLoggerProvider::ProviderName and the literal FRewindDebuggerVLog passes to ReadProvider. The provider class is private, so its name cannot be referenced.
static const FName VisualLoggerProviderName("VisualLoggerProvider");

// The "no controller" object id. Skipped when a possession interval names it.
static constexpr uint64 NoPossessingControllerId = 0;

// The recording whose frames the Rewind Debugger's SetScrubTime moves between: FRewindDebugger's RecordingIndex is always 0
// (a FRewindDebugger member), and FVisualLogCategoryTrack reads the same index ("Legacy Index that is always 0 now").
static constexpr uint32 RewindDebuggerRecordingIndex = 0;

struct FAcceptedVerbosityName
{
	const TCHAR* Name;
	ELogVerbosity::Type Verbosity;
};

// The only names ListVisualLogEntries accepts as a Verbosity threshold. ParseLogVerbosityFromString is not used because it
// turns an unknown name into Log, which would hide a typo as a filter. The "Unknown Verbosity" error message below and the
// header's @param Verbosity list these same names; change all three together.
static const FAcceptedVerbosityName AcceptedVerbosityNames[] =
{
	{ TEXT("Error"), ELogVerbosity::Error },
	{ TEXT("Warning"), ELogVerbosity::Warning },
	{ TEXT("Display"), ELogVerbosity::Display },
	{ TEXT("Log"), ELogVerbosity::Log },
	{ TEXT("Verbose"), ELogVerbosity::Verbose },
	{ TEXT("VeryVerbose"), ELogVerbosity::VeryVerbose },
};

static bool TryParseVerbosityThreshold(const FString& Name, ELogVerbosity::Type& OutThreshold)
{
	for (const FAcceptedVerbosityName& Accepted : AcceptedVerbosityNames)
	{
		if (Name.Equals(Accepted.Name, ESearchCase::IgnoreCase))
		{
			OutThreshold = Accepted.Verbosity;
			return true;
		}
	}
	return false;
}

// Recorded verbosities can carry the SetColor / BreakOnLog flag bits; only the level is compared and printed.
static ELogVerbosity::Type GetVerbosityLevel(const TEnumAsByte<ELogVerbosity::Type> Verbosity)
{
	return static_cast<ELogVerbosity::Type>(Verbosity.GetValue() & ELogVerbosity::VerbosityMask);
}

// EVisualLoggerShapeElement is not a reflected enum, so its names are spelled out here.
static const TCHAR* GetShapeTypeName(const EVisualLoggerShapeElement Type)
{
	switch (Type)
	{
	case EVisualLoggerShapeElement::SinglePoint:
		return TEXT("SinglePoint");
	case EVisualLoggerShapeElement::Sphere:
		return TEXT("Sphere");
	case EVisualLoggerShapeElement::WireSphere:
		return TEXT("WireSphere");
	case EVisualLoggerShapeElement::Segment:
		return TEXT("Segment");
	case EVisualLoggerShapeElement::Path:
		return TEXT("Path");
	case EVisualLoggerShapeElement::Box:
		return TEXT("Box");
	case EVisualLoggerShapeElement::WireBox:
		return TEXT("WireBox");
	case EVisualLoggerShapeElement::Cone:
		return TEXT("Cone");
	case EVisualLoggerShapeElement::WireCone:
		return TEXT("WireCone");
	case EVisualLoggerShapeElement::Cylinder:
		return TEXT("Cylinder");
	case EVisualLoggerShapeElement::WireCylinder:
		return TEXT("WireCylinder");
	case EVisualLoggerShapeElement::Capsule:
		return TEXT("Capsule");
	case EVisualLoggerShapeElement::WireCapsule:
		return TEXT("WireCapsule");
	case EVisualLoggerShapeElement::Polygon:
		return TEXT("Polygon");
	case EVisualLoggerShapeElement::Mesh:
		return TEXT("Mesh");
	case EVisualLoggerShapeElement::NavAreaMesh:
		return TEXT("NavAreaMesh");
	case EVisualLoggerShapeElement::Arrow:
		return TEXT("Arrow");
	case EVisualLoggerShapeElement::Circle:
		return TEXT("Circle");
	case EVisualLoggerShapeElement::WireCircle:
		return TEXT("WireCircle");
	case EVisualLoggerShapeElement::CoordinateSystem:
		return TEXT("CoordinateSystem");
	case EVisualLoggerShapeElement::WorldText:
		return TEXT("WorldText");
	case EVisualLoggerShapeElement::Invalid:
	default:
		return TEXT("Invalid");
	}
}

enum class EVisualLogShapeSizeField : uint8
{
	None,
	Radius,
	Thickness,
};

// Which member of FVisualLogShapeElement's Thickness / Radius / Mag union a shape type's FVisualLogEntry::Add* function
// fills with a caller value. Arrow stores Mag (arrow head size), which is not reported; Capsule,
// Polygon, Mesh, NavAreaMesh and WorldText always store 0 and keep their sizes in Points.
static EVisualLogShapeSizeField GetShapeSizeField(const EVisualLoggerShapeElement Type)
{
	switch (Type)
	{
	case EVisualLoggerShapeElement::Sphere:
	case EVisualLoggerShapeElement::WireSphere:
		return EVisualLogShapeSizeField::Radius;
	case EVisualLoggerShapeElement::SinglePoint:
	case EVisualLoggerShapeElement::Segment:
	case EVisualLoggerShapeElement::Path:
	case EVisualLoggerShapeElement::Box:
	case EVisualLoggerShapeElement::WireBox:
	case EVisualLoggerShapeElement::Cone:
	case EVisualLoggerShapeElement::WireCone:
	case EVisualLoggerShapeElement::Cylinder:
	case EVisualLoggerShapeElement::WireCylinder:
	case EVisualLoggerShapeElement::Circle:
	case EVisualLoggerShapeElement::WireCircle:
	case EVisualLoggerShapeElement::CoordinateSystem:
		return EVisualLogShapeSizeField::Thickness;
	default:
		return EVisualLogShapeSizeField::None;
	}
}

// A pointer to one Visual Logger line or shape. It points into the provider's storage, so it is only valid while the
// provider read lock that was held when it was made is still held.
struct FVisualLogRowRef
{
	double TraceTime = 0.0;
	uint64 OwnerObjectId = 0;
	const FVisualLogEntry* Entry = nullptr;
	bool bShape = false;
	int32 Index = 0;
};

// A copy of one Visual Logger line or shape, taken under the provider read lock so the JSON is built after the lock is released.
struct FVisualLogQueryRow
{
	double TraceTime = 0.0;
	double WorldTime = 0.0;
	uint64 OwnerObjectId = 0;
	FName Category;
	ELogVerbosity::Type Verbosity = ELogVerbosity::NoLogging;
	FString Text;
	TOptional<FVisualLogShapeElement> Shape;
	TOptional<double> RecordingTime;
};

// WorldTime is FVisualLogEntry::WorldTimeStamp: UWorld::TimeSeconds when the row was logged; when the logging object has no
// world, it is the Visual Logger's own time stamp for the entry (FVisualLogger::GetTimeStampForObject), which is not
// recording time. RecordingTime is left unset here; ListVisualLogEntries sets it from the recorded frames.
static FVisualLogQueryRow MakeVisualLogQueryRow(const FVisualLogRowRef& Ref)
{
	FVisualLogQueryRow Row;
	Row.TraceTime = Ref.TraceTime;
	Row.WorldTime = Ref.Entry->WorldTimeStamp;
	Row.OwnerObjectId = Ref.OwnerObjectId;

	if (Ref.bShape)
	{
		const FVisualLogShapeElement& Shape = Ref.Entry->ElementsToDraw[Ref.Index];
		Row.Category = Shape.Category;
		Row.Verbosity = GetVerbosityLevel(Shape.Verbosity);
		Row.Text = Shape.Description;
		Row.Shape = Shape;
	}
	else
	{
		const FVisualLogLine& Line = Ref.Entry->LogLines[Ref.Index];
		Row.Category = Line.Category;
		Row.Verbosity = GetVerbosityLevel(Line.Verbosity);
		Row.Text = Line.Line;
	}

	return Row;
}

// A JSON number for a finite value and a JSON null otherwise: the JSON writer prints a NaN or an infinity as a token that a
// strict parser rejects, which would make the whole answer unreadable.
static TSharedPtr<FJsonValue> MakeFiniteNumberValue(const double Value)
{
	if (FMath::IsFinite(Value))
	{
		return MakeShared<FJsonValueNumber>(Value);
	}
	return MakeShared<FJsonValueNull>();
}

// Sets RecordingTime on each row to the recording time (ElapsedTime) of the last recorded frame at or before the row's
// TraceTime. FVisualLogEntry::TimeStamp is not used: it is the elapsed time of the logging object's own world, which is on a
// different clock from the recorded frames when that world is not the one whose frames the recording keeps. A row stays
// unset when no recorded frame is at or before it, and, in a recording of more than one frame, when that frame is at or before
// the first frame's ElapsedTime: FRewindDebugger::GetScrubTimeInformation selects the second frame for any such time, so the
// scrub cursor cannot rest there. A row also stays unset when its frame lies before the last stretch of the timeline, counted
// back from the newest frame, over which ElapsedTime never decreases, or when its ElapsedTime is not greater than that of every
// frame before the stretch: FRewindDebugger::GetScrubTimeInformation searches the frames by ElapsedTime as one rising
// sequence, so a frame before the stretch whose ElapsedTime is at or above the asked time diverts the search to another
// frame. Takes the GameplayProvider read lock for the duration of the call only, so it is safe to call whenever no other
// provider lock is held. With no rows it does nothing and takes no lock.
static void SetRowRecordingTimes(const TraceServices::IAnalysisSession& Session, TArray<FVisualLogQueryRow>& Rows)
{
	if (Rows.IsEmpty())
	{
		return;
	}

	const IGameplayProvider* GameplayProvider = Session.ReadProvider<IGameplayProvider>(IGameplayProvider::ProviderName);
	if (!GameplayProvider)
	{
		return;
	}

	TraceServices::FProviderReadScopeLock GameplayReadScope(*GameplayProvider);
	const IGameplayProvider::RecordingInfoTimeline* Recording = GameplayProvider->GetRecordingInfo(RewindDebuggerRecordingIndex);
	if (!Recording || Recording->GetEventCount() == 0)
	{
		return;
	}

	const uint64 EventCount = Recording->GetEventCount();

	// Index of the first frame of the last stretch, counted back from the newest frame, over which ElapsedTime never decreases.
	uint64 RisingStretchStart = EventCount - 1;
	while (RisingStretchStart > 0 && Recording->GetEvent(RisingStretchStart - 1).ElapsedTime <= Recording->GetEvent(RisingStretchStart).ElapsedTime)
	{
		--RisingStretchStart;
	}

	// The highest ElapsedTime among the frames before the stretch, or the first frame's when the stretch starts at the first
	// frame. A row's frame must exceed it to keep its time.
	double ElapsedTimeFloor = Recording->GetEvent(0).ElapsedTime;
	for (uint64 FrameIndex = 1; FrameIndex < RisingStretchStart; ++FrameIndex)
	{
		ElapsedTimeFloor = FMath::Max(ElapsedTimeFloor, Recording->GetEvent(FrameIndex).ElapsedTime);
	}

	for (FVisualLogQueryRow& Row : Rows)
	{
		// ProfileTime never decreases with the event index, so the events at or before the row form a prefix. Find its end.
		uint64 Low = 0;
		uint64 High = EventCount;
		while (Low < High)
		{
			const uint64 Middle = Low + (High - Low) / 2;
			if (Recording->GetEvent(Middle).ProfileTime <= Row.TraceTime)
			{
				Low = Middle + 1;
			}
			else
			{
				High = Middle;
			}
		}

		if (Low == 0 || Low - 1 < RisingStretchStart)
		{
			continue;
		}

		const double FrameElapsedTime = Recording->GetEvent(Low - 1).ElapsedTime;
		if (EventCount > 1 && FrameElapsedTime <= ElapsedTimeFloor)
		{
			continue;
		}
		Row.RecordingTime = FrameElapsedTime;
	}
}

static TSharedRef<FJsonObject> MakeVisualLogRowJson(const FVisualLogQueryRow& Row)
{
	TSharedRef<FJsonObject> RowObject = MakeShared<FJsonObject>();
	RowObject->SetNumberField(TEXT("TraceTime"), Row.TraceTime);
	RowObject->SetNumberField(TEXT("WorldTime"), Row.WorldTime);
	RowObject->SetNumberField(TEXT("OwnerObjectId"), static_cast<double>(Row.OwnerObjectId));
	RowObject->SetStringField(TEXT("Kind"), Row.Shape.IsSet() ? TEXT("Shape") : TEXT("Text"));
	RowObject->SetStringField(TEXT("Category"), Row.Category.ToString());
	RowObject->SetStringField(TEXT("Verbosity"), ToString(Row.Verbosity));
	RowObject->SetStringField(TEXT("Text"), Row.Text);

	if (Row.Shape.IsSet())
	{
		const FVisualLogShapeElement& Shape = Row.Shape.GetValue();

		TArray<TSharedPtr<FJsonValue>> PointArray;
		PointArray.Reserve(Shape.Points.Num());
		for (const FVector& Point : Shape.Points)
		{
			TArray<TSharedPtr<FJsonValue>> Coordinates;
			Coordinates.Add(MakeFiniteNumberValue(Point.X));
			Coordinates.Add(MakeFiniteNumberValue(Point.Y));
			Coordinates.Add(MakeFiniteNumberValue(Point.Z));
			PointArray.Add(MakeShared<FJsonValueArray>(MoveTemp(Coordinates)));
		}

		TSharedRef<FJsonObject> ShapeObject = MakeShared<FJsonObject>();
		ShapeObject->SetStringField(TEXT("Type"), GetShapeTypeName(Shape.Type));
		ShapeObject->SetArrayField(TEXT("Points"), MoveTemp(PointArray));

		// A box's Points are local-space corners; the matrix places them in the world.
		if (Shape.Type == EVisualLoggerShapeElement::Box || Shape.Type == EVisualLoggerShapeElement::WireBox)
		{
			TArray<TSharedPtr<FJsonValue>> MatrixRows;
			MatrixRows.Reserve(4);
			for (int32 RowIndex = 0; RowIndex < 4; ++RowIndex)
			{
				TArray<TSharedPtr<FJsonValue>> MatrixColumns;
				MatrixColumns.Reserve(4);
				for (int32 ColumnIndex = 0; ColumnIndex < 4; ++ColumnIndex)
				{
					MatrixColumns.Add(MakeFiniteNumberValue(Shape.TransformationMatrix.M[RowIndex][ColumnIndex]));
				}
				MatrixRows.Add(MakeShared<FJsonValueArray>(MoveTemp(MatrixColumns)));
			}
			ShapeObject->SetArrayField(TEXT("TransformationMatrix"), MoveTemp(MatrixRows));
		}

		switch (GetShapeSizeField(Shape.Type))
		{
		case EVisualLogShapeSizeField::Radius:
			ShapeObject->SetNumberField(TEXT("Radius"), Shape.Radius);
			break;
		case EVisualLogShapeSizeField::Thickness:
			ShapeObject->SetNumberField(TEXT("Thickness"), Shape.Thickness);
			break;
		case EVisualLogShapeSizeField::None:
		default:
			break;
		}

		RowObject->SetObjectField(TEXT("Shape"), MoveTemp(ShapeObject));
	}

	if (Row.RecordingTime.IsSet())
	{
		RowObject->SetNumberField(TEXT("RecordingTime"), Row.RecordingTime.GetValue());
	}

	return RowObject;
}

FString URewindDebuggerVLogToolset::ListVisualLogEntries(
	int64 ObjectId,
	double StartTraceTime,
	double EndTraceTime,
	const FString& CategoryFilter,
	bool bExactCategory,
	const FString& Verbosity,
	bool bFollowPossessingController,
	int32 Limit,
	int32 Offset)
{
	TSharedRef<FJsonObject> Root = MakeShared<FJsonObject>();

	if (!FMath::IsFinite(StartTraceTime) || !FMath::IsFinite(EndTraceTime) || StartTraceTime > EndTraceTime)
	{
		UE_LOGF(LogRewindDebuggerVLogToolset, Log, "ListVisualLogEntries: invalid time window");
		Root->SetStringField(TEXT("Error"), TEXT("StartTraceTime and EndTraceTime must be finite and StartTraceTime must not exceed EndTraceTime."));
		return SerializeJsonObject(Root);
	}

	const bool bFilterVerbosity = !Verbosity.IsEmpty();
	ELogVerbosity::Type VerbosityThreshold = ELogVerbosity::All;
	if (bFilterVerbosity && !TryParseVerbosityThreshold(Verbosity, VerbosityThreshold))
	{
		UE_LOGF(LogRewindDebuggerVLogToolset, Log, "ListVisualLogEntries: unknown Verbosity '%ls'", *Verbosity);
		Root->SetStringField(TEXT("Error"), FString::Printf(TEXT("Unknown Verbosity '%s'. Use Error, Warning, Display, Log, Verbose or VeryVerbose, or leave it empty for all."), *Verbosity));
		return SerializeJsonObject(Root);
	}

	IRewindDebugger* Debugger = IRewindDebugger::Instance();
	if (!Debugger)
	{
		UE_LOGF(LogRewindDebuggerVLogToolset, Log, "ListVisualLogEntries: no IRewindDebugger instance");
		Root->SetStringField(TEXT("Error"), TEXT("Rewind Debugger is not available."));
		return SerializeJsonObject(Root);
	}

	const TraceServices::IAnalysisSession* Session = Debugger->GetAnalysisSession();
	if (!Session)
	{
		UE_LOGF(LogRewindDebuggerVLogToolset, Log, "ListVisualLogEntries: no active analysis session");
		Root->SetStringField(TEXT("Error"), TEXT("No active analysis session."));
		return SerializeJsonObject(Root);
	}

	const IVisualLoggerProvider* VisualLoggerProvider = Session->ReadProvider<IVisualLoggerProvider>(VisualLoggerProviderName);
	if (!VisualLoggerProvider)
	{
		UE_LOGF(LogRewindDebuggerVLogToolset, Log, "ListVisualLogEntries: VisualLoggerProvider not available");
		Root->SetStringField(TEXT("Error"), TEXT("VisualLoggerProvider not available."));
		return SerializeJsonObject(Root);
	}

	const uint64 ObjectIdU64 = static_cast<uint64>(ObjectId);
	TArray<uint64> OwnerObjectIds = { ObjectIdU64 };

	if (bFollowPossessingController)
	{
		const IGameplayProvider* GameplayProvider = Session->ReadProvider<IGameplayProvider>(IGameplayProvider::ProviderName);
		if (!GameplayProvider)
		{
			UE_LOGF(LogRewindDebuggerVLogToolset, Log, "ListVisualLogEntries: GameplayProvider not available");
			Root->SetStringField(TEXT("Error"), TEXT("GameplayProvider not available."));
			return SerializeJsonObject(Root);
		}

		// GameplayProvider lock only. It closes before the Visual Logger provider is locked, so this function never holds
		// two provider locks at once (FRewindDebuggerVLog::CollectRedirectedOwnerIds scopes it the same way).
		TraceServices::FProviderReadScopeLock GameplayReadScope(*GameplayProvider);
		GameplayProvider->EnumeratePossessingControllers(ObjectIdU64, StartTraceTime, EndTraceTime, [&OwnerObjectIds](const uint64 ControllerId)
		{
			if (ControllerId != NoPossessingControllerId)
			{
				OwnerObjectIds.AddUnique(ControllerId);
			}
		});
	}

	// The filter string comes from the caller and is compared with each category's string, never converted to an FName,
	// so arbitrary input stays out of the global name table. The verdict is cached per distinct category FName for this
	// call, so each category's string is built once rather than once per line or shape.
	TMap<FName, bool> CategoryVerdicts;

	auto PassesFilters = [&CategoryFilter, bExactCategory, &CategoryVerdicts, bFilterVerbosity, VerbosityThreshold](const FName Category, const ELogVerbosity::Type VerbosityLevel)
	{
		if (bFilterVerbosity && VerbosityLevel > VerbosityThreshold)
		{
			return false;
		}
		if (CategoryFilter.IsEmpty())
		{
			return true;
		}
		if (const bool* CachedVerdict = CategoryVerdicts.Find(Category))
		{
			return *CachedVerdict;
		}
		const FString CategoryName = Category.ToString();
		const bool bMatches = bExactCategory
			? CategoryName.Equals(CategoryFilter, ESearchCase::IgnoreCase)
			: CategoryName.Contains(CategoryFilter, ESearchCase::IgnoreCase);
		CategoryVerdicts.Add(Category, bMatches);
		return bMatches;
	};

	TArray<FVisualLogRowRef> RowRefs;
	TArray<FVisualLogQueryRow> PageRows;
	int32 TotalRows = 0;

	{
		// The Visual Logger provider lock only, while a live or file analysis thread may be appending entries. The lock is
		// taken once: matches are collected as pointers, sorted and paged, and only the page rows are copied. Nothing that
		// points into the provider is used after the lock is released.
		TraceServices::FProviderReadScopeLock VisualLoggerReadScope(*VisualLoggerProvider);

		for (const uint64 OwnerId : OwnerObjectIds)
		{
			VisualLoggerProvider->ReadVisualLogEntryTimeline(OwnerId,
				[StartTraceTime, EndTraceTime, OwnerId, &PassesFilters, &RowRefs](const IVisualLoggerProvider::VisualLogEntryTimeline& Timeline)
				{
					Timeline.EnumerateEvents(StartTraceTime, EndTraceTime,
						[StartTraceTime, EndTraceTime, OwnerId, &PassesFilters, &RowRefs](double EntryStartTime, double /*EntryEndTime*/, uint32 /*Depth*/, const FVisualLogEntry& Entry) -> TraceServices::EEventEnumerate
						{
							// Same re-check as the VLog track: a point timeline set to enumerate outside its range also
							// reports the entries just before and after the window.
							if (EntryStartTime < StartTraceTime || EntryStartTime > EndTraceTime)
							{
								return TraceServices::EEventEnumerate::Continue;
							}

							for (int32 LineIndex = 0; LineIndex < Entry.LogLines.Num(); ++LineIndex)
							{
								const FVisualLogLine& Line = Entry.LogLines[LineIndex];
								if (PassesFilters(Line.Category, GetVerbosityLevel(Line.Verbosity)))
								{
									RowRefs.Add({ EntryStartTime, OwnerId, &Entry, false, LineIndex });
								}
							}

							for (int32 ShapeIndex = 0; ShapeIndex < Entry.ElementsToDraw.Num(); ++ShapeIndex)
							{
								const FVisualLogShapeElement& Shape = Entry.ElementsToDraw[ShapeIndex];
								if (PassesFilters(Shape.Category, GetVerbosityLevel(Shape.Verbosity)))
								{
									RowRefs.Add({ EntryStartTime, OwnerId, &Entry, true, ShapeIndex });
								}
							}

							return TraceServices::EEventEnumerate::Continue;
						});
				});
		}

		RowRefs.StableSort([](const FVisualLogRowRef& A, const FVisualLogRowRef& B) { return A.TraceTime < B.TraceTime; });

		// Same paging as RewindDebuggerToolset's ListObjectTraceEvents, with the end index computed without overflowing StartIdx + Limit.
		TotalRows = RowRefs.Num();
		const int32 ClampedOffset = FMath::Max(Offset, 0);
		const int32 StartIdx = FMath::Min(ClampedOffset, RowRefs.Num());
		const int32 EndIdx = (Limit <= 0) ? RowRefs.Num() : StartIdx + FMath::Min(Limit, RowRefs.Num() - StartIdx);

		PageRows.Reserve(EndIdx - StartIdx);
		for (int32 Idx = StartIdx; Idx < EndIdx; ++Idx)
		{
			PageRows.Add(MakeVisualLogQueryRow(RowRefs[Idx]));
		}
	}

	// Runs after the Visual Logger lock is released: the two provider locks are never held together.
	SetRowRecordingTimes(*Session, PageRows);

	TArray<TSharedPtr<FJsonValue>> OwnerArray;
	for (const uint64 OwnerId : OwnerObjectIds)
	{
		OwnerArray.Add(MakeShared<FJsonValueNumber>(static_cast<double>(OwnerId)));
	}

	TArray<TSharedPtr<FJsonValue>> RowArray;
	for (const FVisualLogQueryRow& Row : PageRows)
	{
		RowArray.Add(MakeShared<FJsonValueObject>(MakeVisualLogRowJson(Row)));
	}

	Root->SetArrayField(TEXT("OwnerObjectIds"), MoveTemp(OwnerArray));
	Root->SetNumberField(TEXT("TotalRows"), TotalRows);
	Root->SetArrayField(TEXT("Rows"), MoveTemp(RowArray));
	return SerializeJsonObject(Root);
}

bool URewindDebuggerVLogToolset::IsToolsetHidden_Implementation(const TScriptInterface<IToolsetPermissionProvider>& Provider) const
{
	return Provider->IsRestricted();
}
