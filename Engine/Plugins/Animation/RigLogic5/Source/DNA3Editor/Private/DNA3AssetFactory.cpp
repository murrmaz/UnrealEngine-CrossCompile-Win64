// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "DNA3AssetFactory.h"

#include "DNA3Asset.h"
#include "DNA3AssetImportData.h"
#include "DNA3ByteSource.h"
#include "DNA3CoordinateConvention.h"
#include "DNA3CoordinateSystem.h"
#include "DNA3Editor.h"
#include "DNA3Image.h"
#include "DNA3ImportDialogModel.h"
#include "DNA3ImportOptions.h"
#include "DNA3ImportSteps.h"
#include "DNA3Module.h"
#include "DNA3ObjectCensus.h"
#include "DNA3VendoredRevisions.h"
#include "SDNA3ImportDialog.h"

#include "AssetImportTask.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "Editor.h"
#include "EditorFramework/AssetImportData.h"
#include "Framework/Application/SlateApplication.h"
#include "HAL/PlatformTime.h"
#include "Logging/MessageLog.h"
#include "Logging/TokenizedMessage.h"
#include "Misc/App.h"
#include "Misc/FeedbackContext.h"
#include "Misc/FileHelper.h"
#include "Misc/Optional.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Misc/ScopedSlowTask.h"
#include "Misc/SecureHash.h"
#include "Misc/UObjectToken.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "Subsystems/ImportSubsystem.h"
#include "Templates/Casts.h"
#include "Templates/ValueOrError.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"

#include <arrayview/ArrayView.h>
#include <dna3/DNA.h>
#include <dna3/Fragment.h>
#include <dna3/Types.h>
#include <dna3/types/Objects.h>
#include <dna3/views/Descriptor.h>
#include <dna3algo/Characterization.h>
#include <dna3algo/CoordinateSystem.h>
#include <pma/ScopedPtr.h>
#include <n2io/Filter.h>
#include <n2io/Image.h>
#include <tdm/Types.h>
#include <trio/streams/MemoryStream.h>

#include <cstddef>

#include UE_INLINE_GENERATED_CPP_BY_NAME(DNA3AssetFactory)

#define LOCTEXT_NAMESPACE "DNA3AssetFactory"

namespace UE::DNA3Editor::Private
{
	static TArray<uint32> AssetIdsOf(const dna3::DNA& DNA)
	{
		TArray<uint32> AssetIds;
		for (const dna3::Fragment* Fragment : DNA.fragments())
		{
			AssetIds.AddUnique(Fragment->assetId());
		}
		return AssetIds;
	}

	static FString Join(const TArray<uint32>& Values)
	{
		FString Text;
		for (const uint32 Value : Values)
		{
			Text += Text.IsEmpty() ? FString::Printf(TEXT("%u"), Value) : FString::Printf(TEXT(", %u"), Value);
		}
		return Text;
	}

	// The units an import takes: of one asset's fragments, every fragment of it or the listed ones, or,
	// where a composition's assets are given, of every fragment of those.
	class FFragmentsFilter final : public n2io::ImageFilter
	{
	public:
		FFragmentsFilter(uint32 InAssetId, TConstArrayView<uint32> InFragmentIds, TConstArrayView<uint32> InComposedAssetIds) :
			AssetId(InAssetId),
			FragmentIds(InFragmentIds),
			ComposedAssetIds(InComposedAssetIds)
		{
		}

		bool Keeps(uint32 InAssetId, uint32 InFragmentId) const
		{
			if (!ComposedAssetIds.IsEmpty())
			{
				return ComposedAssetIds.Contains(InAssetId);
			}
			return InAssetId == AssetId && (FragmentIds.IsEmpty() || FragmentIds.Contains(InFragmentId));
		}

		bool isUnitNeeded(const n2io::UnitQuery& Unit, const n2io::FilterContext*) const override
		{
			return Keeps(Unit.assetId, Unit.fragmentId);
		}

		bool isUnitRangeNeeded(const n2io::UnitRangeQuery& Range, const n2io::FilterContext*) const override
		{
			return Keeps(Range.assetId, Range.fragmentId);
		}

	private:
		uint32 AssetId;
		TConstArrayView<uint32> FragmentIds;
		TConstArrayView<uint32> ComposedAssetIds;
	};

	// The fragments Filter keeps out of an image holding more: a load through Filter then a Canonical
	// save, which rebuilds the manifest for the subset and keeps every kept unit's bytes and hash.
	static TValueOrError<TArray<uint8>, dna3::Result> ExtractFragments(TConstArrayView<uint8> ImageBytes, const FFragmentsFilter& Filter, pma::MemoryResource* MemRes)
	{
		pma::ScopedPtr<trio::MemoryStream> Source = pma::makeScoped<trio::MemoryStream>(MemRes);
		if (!Source->write(reinterpret_cast<const char*>(ImageBytes.GetData()), static_cast<std::size_t>(ImageBytes.Num())) || !Source->seek(0))
		{
			return MakeError(dna3::Result(dna3::Status::LoadFailed, 0));
		}
		pma::ScopedPtr<dna3::DNA> Filtered = pma::makeScoped<dna3::DNA>(MemRes);
		const dna3::Result Loaded = Filtered->load(Source.get(), &Filter);
		if (!Loaded)
		{
			return MakeError(Loaded);
		}
		pma::ScopedPtr<trio::MemoryStream> Target = pma::makeScoped<trio::MemoryStream>(MemRes);
		const dna3::Result Saved = Filtered->save(Target.get(), dna3::SavePolicy::Canonical);
		if (!Saved)
		{
			return MakeError(Saved);
		}
		TArray<uint8> Extracted = UE::DNA3Module::BytesOf(*Target);
		if (Extracted.IsEmpty())
		{
			return MakeError(dna3::Result(dna3::Status::SaveFailed, 0));
		}
		return MakeValue(MoveTemp(Extracted));
	}

	// The image re-expressed under Convention: a mutable load, dna3algo's conversion in place, a Canonical
	// save. Empty when a step refuses, the refusal said through Warn and, where Report is not null, set in it as
	// CoordinateSystem with the step's verdict. ImageBytes hold at least one fragment.
	static TArray<uint8> ConvertCoordinateSystem(const FString& Filename, TConstArrayView<uint8> ImageBytes, const FCoordinateConvention& Convention, pma::MemoryResource* MemRes, FFeedbackContext* Warn, const UObject* Asset, FDNA3ImportReport* Report)
	{
		const auto Refused = [&Filename, Warn, Asset, Report](const TCHAR* Step, const char* Verdict)
		{
			LogImportLine(Warn, ELogVerbosity::Error, FString::Printf(TEXT("%s: %s: %s"), *Filename, Step, UTF8_TO_TCHAR(Verdict)), Asset);
			if (Report != nullptr)
			{
				Report->Refusal = EDNA3ImportRefusal::CoordinateSystem;
				Report->Verdict = UTF8_TO_TCHAR(Verdict);
			}
			return TArray<uint8>();
		};
		pma::ScopedPtr<trio::MemoryStream> Source = pma::makeScoped<trio::MemoryStream>(MemRes);
		pma::ScopedPtr<dna3::DNA> DNA = pma::makeScoped<dna3::DNA>(MemRes);
		dna3::Result Result(dna3::Status::LoadFailed, 0);
		if (Source->write(reinterpret_cast<const char*>(ImageBytes.GetData()), static_cast<std::size_t>(ImageBytes.Num())) && Source->seek(0))
		{
			Result = DNA->load(Source.get());
		}
		if (!Result)
		{
			return Refused(TEXT("the image does not load for the coordinate system conversion"), dna3::statusName(Result.status));
		}

		const dna3::DNA& Loaded = *DNA;
		const tdm::rot_seq Sequence = SequenceUnder(FragmentsOf(Loaded), Convention);
		const dna3algo::Result Converted = dna3algo::convertCoordinateSystem(DNA.get(), Convention.Axes, Sequence, Convention.Signs, Convention.Winding, MemRes);
		if (!Converted)
		{
			return Refused(TEXT("the coordinate system conversion refused the image"), dna3algo::statusName(Converted.status));
		}

		pma::ScopedPtr<trio::MemoryStream> Target = pma::makeScoped<trio::MemoryStream>(MemRes);
		Result = DNA->save(Target.get(), dna3::SavePolicy::Canonical);
		TArray<uint8> ConvertedBytes;
		if (Result)
		{
			ConvertedBytes = UE::DNA3Module::BytesOf(*Target);
			Result = ConvertedBytes.IsEmpty() ? dna3::Result(dna3::Status::SaveFailed, 0) : Result;
		}
		if (!Result)
		{
			return Refused(TEXT("the converted image does not save"), dna3::statusName(Result.status));
		}
		return ConvertedBytes;
	}

	// A composition as a log line names it: by its id.
	static FString Describe(n2io::PersistentId Composition)
	{
		return FString::Printf(TEXT("composition %u of fragment %u of asset %u"), Composition.ordinal(), static_cast<uint32>(Composition.fragmentId()), static_cast<uint32>(Composition.assetId()));
	}

	// "12 warnings", "1 warning", "no warnings".
	static FString Counted(int32 Num, const TCHAR* Noun)
	{
		return Num == 0 ? FString::Printf(TEXT("no %ss"), Noun) : FString::Printf(TEXT("%d %s%s"), Num, Noun, Num == 1 ? TEXT("") : TEXT("s"));
	}

	void ListCounted(FString& List, const FString& Name, int32 Num)
	{
		List += FString::Printf(TEXT("%s%s x%d"), List.IsEmpty() ? TEXT("") : TEXT(", "), *Name, Num);
	}

	// The issues of one severity as a log line states them: "12 warnings (OrphanRawControl x12)".
	static FString Summarize(TConstArrayView<FDNA3IssueStats> IssueStats, EDNA3IssueSeverity Severity)
	{
		const bool bErrors = Severity == EDNA3IssueSeverity::Error;
		int32 Num = 0;
		FString ByCode;
		for (const FDNA3IssueStats& Stats : IssueStats)
		{
			if (Stats.Severity == Severity)
			{
				Num += Stats.NumIssues;
				ListCounted(ByCode, Stats.Code.ToString(), Stats.NumIssues);
			}
		}
		const FString Total = Counted(Num, bErrors ? TEXT("error") : TEXT("warning"));
		return Num == 0 ? Total : FString::Printf(TEXT("%s (%s)"), *Total, *ByCode);
	}

	// The refusing gate's line of an FDNA3Image::Import, under the semantic validation with the findings
	// counted by code; empty where the image was made. Subject names the file, and the asset taken of it where
	// one is; Stage names the image: as read or as stored.
	static FString RefusalOf(const FString& Subject, const TCHAR* Stage, const FDNA3ImportReport& Report)
	{
		switch (Report.Refusal)
		{
		case EDNA3ImportRefusal::None:
		// FDNA3Image::Import reports no conversion; ConvertCoordinateSystem says its own line.
		case EDNA3ImportRefusal::CoordinateSystem:
			break;
		case EDNA3ImportRefusal::Load:
			return FString::Printf(TEXT("%s: the image failed the load gates: %s"), *Subject, *Report.Verdict);
		case EDNA3ImportRefusal::Structural:
			return FString::Printf(TEXT("%s: the image %s failed the structural validation gates: %s"), *Subject, Stage, *Report.Verdict);
		case EDNA3ImportRefusal::Semantic:
			return FString::Printf(TEXT("%s: the image %s failed the semantic validation: %s, %s, %s"), *Subject, Stage, *Report.Verdict,
				*Summarize(Report.IssueStats, EDNA3IssueSeverity::Error), *Summarize(Report.IssueStats, EDNA3IssueSeverity::Warning));
		}
		return FString();
	}

	// FDNA3Image::Import of Bytes under every tier, dna3algo::validate where bSemantic, a refusal said through Warn:
	// RefusalOf's line, then under the semantic validation the first Error finding.
	static FDNA3ImportedImage Import(const FString& Subject, const TCHAR* Stage, TArray<uint8>&& Bytes, bool bSemantic, FFeedbackContext* Warn, const UObject* Asset)
	{
		// The findings FDNA3Image::Import logs name no file: this line reports whose they are.
		UE_LOGF(LogDNA3Editor, Verbose, "%ls: importing the image %ls", *Subject, Stage);
		FDNA3ImportedImage Imported = FDNA3Image::Import(MoveTemp(Bytes), dna3::ValidationTier::All, bSemantic);
		const FString Refusal = RefusalOf(Subject, Stage, Imported.Report);
		if (!Refusal.IsEmpty())
		{
			LogImportLine(Warn, ELogVerbosity::Error, Refusal, Asset);
		}
		if (Imported.Report.Refusal == EDNA3ImportRefusal::Semantic && !Imported.Report.FirstError.IsEmpty())
		{
			LogImportLine(Warn, ELogVerbosity::Error, FString::Printf(TEXT("%s: the image %s: the first error: %s"), *Subject, Stage, *Imported.Report.FirstError), Asset);
		}
		return Imported;
	}

	// Whether Asset holds the DNA3 asset Options take of Source, under the composition they take it
	// under: the identity a reimport keys on.
	static bool HoldsTheAsset(const UDNA3Asset& Asset, const FDNA3ImportSource& Source, const UDNA3ImportOptions& Options)
	{
		const UDNA3AssetImportData* Recorded = Asset.AssetImportData;
		if (Source.Image.IsValid() && Recorded != nullptr && static_cast<int64>(Recorded->AssetId) == Options.AssetId && Asset.GetComposition() == Options.Composition.GetId())
		{
			const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> Locked = Source.Image->TryLock();
			for (const dna3::Fragment* Fragment : FragmentsOf(Locked->GetDNA()))
			{
				if (Fragment->assetId() == Recorded->AssetId)
				{
					return Fragment->databaseId() == Recorded->DatabaseId;
				}
			}
		}
		return false;
	}

	// Which UDNA3Asset at a destination an import goes into.
	enum class EImportOver : uint8
	{
		AnyAsset,
		// One holding the DNA3 asset imported, under the composition imported.
		SameAsset,
	};

	// What Options take of Source imported at (Outer, Name): into the UDNA3Asset already there, which a refusal
	// leaves as it was, else into a new one, which a refusal leaves no trace of. No asset on a refusal, where
	// another class of object holds the name and where Over refuses the asset there.
	static FDNA3ImportResult ImportAt(const FDNA3ImportSource& Source, const UDNA3ImportOptions& Options, UObject* Outer, UClass* Class, FName Name, EObjectFlags Flags, EImportOver Over, FFeedbackContext* Warn)
	{
		FDNA3ImportResult Imported;
		// A source that did not pass has said its refusal: nothing of the destination is checked or said.
		if (!Source.Image.IsValid())
		{
			return Imported;
		}
		UObject* Existing = StaticFindObjectFast(UObject::StaticClass(), Outer, Name, EFindObjectFlags::None, RF_NoFlags, EInternalObjectFlags::Garbage);
		UDNA3Asset* Asset = Cast<UDNA3Asset>(Existing);
		if (Existing != nullptr && (Asset == nullptr || (Over == EImportOver::SameAsset && !HoldsTheAsset(*Asset, Source, Options))))
		{
			LogImportLine(Warn, ELogVerbosity::Error, FString::Printf(TEXT("%s: %s holds something other than DNA3 asset %lld of the file, or holds it under another composition; nothing is imported over it"),
				*Source.Filename, *Existing->GetPathName(), static_cast<long long>(Options.AssetId)), Existing);
			return Imported;
		}
		const bool bCreated = Asset == nullptr;
		if (bCreated)
		{
			Asset = NewObject<UDNA3Asset>(Outer, Class, Name, Flags | RF_Public | RF_Standalone | RF_Transactional);
		}
		if (!UDNA3AssetFactory::ImportSource(Source, Options, Asset, Warn, &Imported.Report))
		{
			if (bCreated)
			{
				Asset->ClearFlags(RF_Public | RF_Standalone);
				Asset->MarkAsGarbage();
			}
			return Imported;
		}
		if (Source.DNA3ToolsRevision.IsEmpty())
		{
			Asset->AssetImportData->Update(Source.Filename);
		}
		else
		{
			Asset->AssetImportData->SourceData = FAssetImportInfo();
		}
		Imported.Asset = Asset;
		Imported.bCreated = bCreated;
		return Imported;
	}

	// Whether Name can name an asset and, under Path, its package. An image's text is hostile: it may hold
	// what no name may, a NUL, or more than a name's length.
	static bool NamesAnAsset(const FString& Path, const FString& Name)
	{
		// FindChar searches the terminator too: a NUL before it is one the text holds.
		int32 Nul = INDEX_NONE;
		Name.FindChar(TEXT('\0'), Nul);
		return Nul == Name.Len() && Path.Len() + 1 + Name.Len() < NAME_SIZE &&
			FName::IsValidXName(Name, INVALID_OBJECTNAME_CHARACTERS INVALID_LONGPACKAGE_CHARACTERS);
	}

	UPackage* PackageBeside(const UPackage& Beside, const FString& Name)
	{
		UPackage* Package = CreatePackage(*(FPackageName::GetLongPackagePath(Beside.GetName()) / Name));
		Package->ClearGarbage();
		Package->SetFlags(Beside.GetFlags() & RF_Transient);
		Package->FullyLoad();
		return Package;
	}

	void LogImportLine(FFeedbackContext* Warn, ELogVerbosity::Type Verbosity, const FString& Line, const UObject* Asset)
	{
		(Warn != nullptr ? Warn : GWarn)->Log(LogDNA3Editor.GetCategoryName(), Verbosity, Line);
		// The feedback context has logged the line once.
		FMessageLog Messages(TEXT("AssetTools"));
		Messages.SuppressLoggingToOutputLog(true);
		const TSharedRef<FTokenizedMessage> Message = FTokenizedMessage::Create(Verbosity == ELogVerbosity::Error ? EMessageSeverity::Error : EMessageSeverity::Warning);
		if (Asset != nullptr)
		{
			Message->AddToken(FUObjectToken::Create(Asset));
		}
		Message->AddToken(FTextToken::Create(FText::FromString(Line)));
		Messages.AddMessage(Message);
	}

	void Refuse(FDNA3ImportSource& Source, double ReadStart, const FString& Line, FFeedbackContext* Warn)
	{
		Source.Refusal = Line;
		Source.ReadSeconds = FPlatformTime::Seconds() - ReadStart;
		LogImportLine(Warn, ELogVerbosity::Error, Line);
	}

	void ImportAsRead(FDNA3ImportSource& Source, TArray<uint8>&& ImageBytes, double ReadStart, FFeedbackContext* Warn)
	{
		const double ValidationStart = FPlatformTime::Seconds();
		FDNA3ImportedImage Imported = Import(Source.Filename, TEXT("as read"), MoveTemp(ImageBytes), false, Warn, nullptr);
		Source.Image = MoveTemp(Imported.Image);
		Source.Report = MoveTemp(Imported.Report);
		Source.Refusal = RefusalOf(Source.Filename, TEXT("as read"), Source.Report);
		Source.ValidationSeconds = FPlatformTime::Seconds() - ValidationStart;
		Source.ReadSeconds = FPlatformTime::Seconds() - ReadStart;
	}

	// The import's success line: where the asset went, what it holds in numbers, a conversion's report and
	// the warnings counted by code.
	static FString DescribeImport(const FDNA3ImportSource& Source, const UDNA3Asset& Asset, const FDNA3Image& Image, const dna3::DNA& Stored, uint32 TakenAssetId, n2io::PersistentId Composition, const FDNA3ImportReport& Report)
	{
		const UDNA3AssetImportData& ImportData = *Asset.AssetImportData;
		const FString Under = Composition == n2io::PersistentId() ? FString() : FString::Printf(TEXT(" under %s, %s"), *Describe(Composition), *Counted(AssetIdsOf(Stored).Num(), TEXT("asset")));
		const FString Holds = FString::Printf(TEXT("%s, %s, %s, %s, %lld bytes"), *Counted(FragmentsOf(Stored).Num(), TEXT("fragment")), *Counted(static_cast<int32>(ImportData.NumLODs), TEXT("LOD")),
			*Counted(UE::DNA3Editor::CountDefinedObjects(Stored, dna3::objects::Joint), TEXT("joint")), *Counted(UE::DNA3Editor::CountDefinedObjects(Stored, dna3::objects::RawControl), TEXT("raw control")),
			static_cast<long long>(Image.GetBytes().Num()));
		const FString Conversion = Source.Conversion.IsEmpty() ? FString() : FString::Printf(TEXT("; legacy conversion %s"), *Source.Conversion);
		return FString::Printf(TEXT("%s: imported into %s: asset %u of database %u%s, %s%s; %s"), *Source.Filename, *Asset.GetPathName(), TakenAssetId, ImportData.DatabaseId,
			*Under, *Holds, *Conversion, *Summarize(Report.IssueStats, EDNA3IssueSeverity::Warning));
	}
}

UDNA3AssetFactory::UDNA3AssetFactory()
{
	bCreateNew = false;
	bEditorImport = true;
	bText = false;
	SupportedClass = UDNA3Asset::StaticClass();

	Formats.Add(TEXT("dna3;DNA3 rig data"));
}

bool UDNA3AssetFactory::FactoryCanImport(const FString& Filename)
{
	const FString Extension = FPaths::GetExtension(Filename).ToLower();
	return Extension == TEXT("dna3");
}

UObject* UDNA3AssetFactory::FactoryCreateFile(UClass* InClass, UObject* InParent, FName InName, EObjectFlags InFlags, const FString& Filename, const TCHAR* Parms, FFeedbackContext* Warn, bool& bOutOperationCanceled)
{
	using namespace UE::DNA3Editor::Private;

	bOutOperationCanceled = false;
	const UDNA3ImportOptions* Options = GetDefault<UDNA3ImportOptions>();
	if (const UObject* TaskOptions = AssetImportTask != nullptr ? static_cast<const UObject*>(AssetImportTask->Options) : nullptr)
	{
		Options = Cast<UDNA3ImportOptions>(TaskOptions);
		if (Options == nullptr)
		{
			LogImportLine(Warn, ELogVerbosity::Error, FString::Printf(TEXT("%s: the import task's options are a %s, not UDNA3ImportOptions; nothing is imported"), *Filename, *TaskOptions->GetClass()->GetName()));
			return nullptr;
		}
	}
	const FDNA3ImportResult Imported = ImportInteractive(ReadSource(Filename, Warn), *Options, InClass, [InParent]() { return InParent; }, InName, InFlags, Parms, Warn);
	bOutOperationCanceled = Imported.bOperationCanceled;
	return Imported.Asset;
}

// A further asset is named InName_<the asset's or composition's name as the image states it>, or InName_<its
// id> (a composition's: its asset's and fragment's id, then its ordinal) where the image states none, one no
// asset can bear, or one an earlier asset took. A UDNA3Asset at a destination is imported into, so a refusal
// leaves it as it was; at a further destination only where it holds that same DNA3 asset of the same database
// under the same composition, else it is left alone and that asset left out. The first asset refused fails
// the import; a further one refused is logged and left out.
FDNA3ImportResult UDNA3AssetFactory::ImportInteractive(const FDNA3ImportSource& Source, const UDNA3ImportOptions& InOptions, UClass* InClass, TFunctionRef<UObject*()> MakeParent, FName InName, EObjectFlags InFlags, const TCHAR* Parms, FFeedbackContext* Warn)
{
	using namespace UE::DNA3Editor::Private;

	FDNA3ImportResult Imported;
	const UDNA3ImportOptions* Options = &InOptions;

	// What the dialog confirmed, one import per UDNA3Asset; none where nobody is asked and Options name
	// the one asset.
	TArray<FDNA3ImportDialogImport> Ticked;
	if (IsInteractiveImport())
	{
		FDNA3ImportDialogModel Model(Source, *Options);
		if (DialogPresenter ? DialogPresenter(Model) : SDNA3ImportDialog::ShowModal(Model))
		{
			Ticked = Model.MakeImports();
		}
		if (Ticked.IsEmpty())
		{
			// A source that did not pass was shown with its refusal and has failed; anything else was cancelled.
			Imported.bOperationCanceled = Source.Image.IsValid();
			return Imported;
		}
	}
	return ImportTicked(Source, Ticked, *Options, InClass, MakeParent, InName, InFlags, Parms, Warn);
}

FDNA3ImportResult UDNA3AssetFactory::ImportTicked(const FDNA3ImportSource& Source, TConstArrayView<FDNA3ImportDialogImport> Ticked, const UDNA3ImportOptions& Options, UClass* InClass, TFunctionRef<UObject*()> MakeParent, FName InName, EObjectFlags InFlags, const TCHAR* Parms, FFeedbackContext* Warn)
{
	using namespace UE::DNA3Editor::Private;

	FDNA3ImportResult Imported;
	AdditionalImportedObjects.Empty();
	const FString& Filename = Source.Filename;
	UObject* InParent = MakeParent();
	UImportSubsystem* ImportSubsystem = GEditor->GetEditorSubsystem<UImportSubsystem>();
	ImportSubsystem->BroadcastAssetPreImport(this, InClass, InParent, InName, Parms);

	Imported = ImportAt(Source, Ticked.IsEmpty() ? Options : *Ticked[0].Options, InParent, InClass, InName, InFlags, EImportOver::AnyAsset, Warn);
	UDNA3Asset* First = Imported.Asset;
	const UPackage* Beside = InParent->GetOutermost();
	const FString Path = FPackageName::GetLongPackagePath(Beside->GetName());
	TArray<FString> Names;
	for (int32 Index = 1; First != nullptr && Index < Ticked.Num(); ++Index)
	{
		const n2io::PersistentId Composition = Ticked[Index].Options->Composition.GetId();
		const FString ById = Composition == n2io::PersistentId()
			? FString::Printf(TEXT("%s_%lld"), *InName.ToString(), static_cast<long long>(Ticked[Index].Options->AssetId))
			: FString::Printf(TEXT("%s_%lld_%u_%u"), *InName.ToString(), static_cast<long long>(Ticked[Index].Options->AssetId), static_cast<uint32>(Composition.fragmentId()), Composition.ordinal());
		FString Name = FString::Printf(TEXT("%s_%s"), *InName.ToString(), *Ticked[Index].AssetName);
		if (Ticked[Index].AssetName.IsEmpty() || !NamesAnAsset(Path, Name) || Names.Contains(Name))
		{
			Name = ById;
		}
		// An earlier asset may state the name this one's id reads as.
		while (Names.Contains(Name))
		{
			Name += TEXT("_");
		}
		if (!NamesAnAsset(Path, Name))
		{
			LogImportLine(Warn, ELogVerbosity::Error, FString::Printf(TEXT("%s: no name beside %s fits asset %lld; it is not imported"), *Filename, *InName.ToString(), static_cast<long long>(Ticked[Index].Options->AssetId)), First);
			continue;
		}
		Names.Add(Name);
		UPackage* Package = PackageBeside(*Beside, Name);
		const FDNA3ImportResult Further = ImportAt(Source, *Ticked[Index].Options, Package, InClass, FName(*Name), InFlags, EImportOver::SameAsset, Warn);
		if (Further.Asset != nullptr)
		{
			if (Further.bCreated && Further.Asset->IsAsset())
			{
				FAssetRegistryModule::AssetCreated(Further.Asset);
			}
			AdditionalImportedObjects.Add(Further.Asset);
		}
	}

	ImportSubsystem->BroadcastAssetPostImport(this, First);
	return Imported;
}

bool UDNA3AssetFactory::CanReimport(UObject* Obj, TArray<FString>& OutFilenames)
{
	// Only an asset made from a .dna3 file records a file the factory reads.
	const UDNA3Asset* Asset = Cast<UDNA3Asset>(Obj);
	if (Asset == nullptr || Asset->AssetImportData == nullptr || Asset->AssetImportData->GetSourceFileCount() == 0)
	{
		return false;
	}
	Asset->AssetImportData->ExtractFilenames(OutFilenames);
	return true;
}

void UDNA3AssetFactory::SetReimportPaths(UObject* Obj, const TArray<FString>& NewReimportPaths)
{
	UDNA3Asset* Asset = Cast<UDNA3Asset>(Obj);
	if (Asset != nullptr && Asset->AssetImportData != nullptr && NewReimportPaths.Num() == 1)
	{
		Asset->AssetImportData->UpdateFilenameOnly(NewReimportPaths[0]);
	}
}

EReimportResult::Type UDNA3AssetFactory::Reimport(UObject* Obj)
{
	UDNA3Asset* Asset = Cast<UDNA3Asset>(Obj);
	TArray<FString> Filenames;
	if (!CanReimport(Obj, Filenames))
	{
		return EReimportResult::Failed;
	}
	const FString Filename = Asset->AssetImportData->GetFirstFilename();
	if (Filename.IsEmpty())
	{
		return EReimportResult::Failed;
	}

	// The asset keeps its identity across a reimport: the source must hold the asset this one is.
	const TStrongObjectPtr<UDNA3ImportOptions> Options(NewObject<UDNA3ImportOptions>(GetTransientPackage()));
	Options->AssetId = static_cast<int64>(Asset->AssetImportData->AssetId);
	Options->FragmentIds = Asset->AssetImportData->FragmentIds;
	Options->Composition = FDNA3PersistentId(Asset->GetComposition());
	Options->CoordinateSystem = Asset->AssetImportData->CoordinateSystem;
	if (!ImportFile(Filename, *Options, Asset))
	{
		return EReimportResult::Failed;
	}
	Asset->AssetImportData->Update(Filename);
	return EReimportResult::Succeeded;
}

bool UDNA3AssetFactory::IsInteractiveImport() const
{
	if (DialogPresenter)
	{
		return AutomatedImportData == nullptr && (AssetImportTask == nullptr || !AssetImportTask->bAutomated);
	}
	return !IsAutomatedImport() && !FApp::IsUnattended() && !IsRunningCommandlet() && !UE::IsRunningUnattendedScript() &&
		FSlateApplication::IsInitialized() && FSlateApplication::Get().CanAddModalWindow();
}

bool UDNA3AssetFactory::ImportFile(const FString& Filename, const UDNA3ImportOptions& Options, UDNA3Asset* Asset, FFeedbackContext* Warn)
{
	return Asset != nullptr && ImportSource(ReadSource(Filename, Warn), Options, Asset, Warn);
}

FDNA3ImportSource UDNA3AssetFactory::ReadSource(const FString& Filename, FFeedbackContext* Warn)
{
	using namespace UE::DNA3Editor::Private;

	TRACE_CPUPROFILER_EVENT_SCOPE(UDNA3AssetFactory::ReadSource);
	const double ReadStart = FPlatformTime::Seconds();
	FDNA3ImportSource Source;
	Source.Filename = Filename;
	if (FPaths::GetExtension(Filename).ToLower() != TEXT("dna3"))
	{
		Refuse(Source, ReadStart, FString::Printf(TEXT("%s: not a .dna3 file"), *Filename), Warn);
		return Source;
	}
	FScopedSlowTask Progress(2.0f, LOCTEXT("Reading", "Reading the DNA3 file"), true, Warn != nullptr ? *Warn : *GWarn);
	Progress.EnterProgressFrame(1.0f);
	TArray<uint8> ImageBytes;
	if (!FFileHelper::LoadFileToArray(ImageBytes, *Filename))
	{
		Refuse(Source, ReadStart, FString::Printf(TEXT("%s: the file could not be read"), *Filename), Warn);
		return Source;
	}
	Progress.EnterProgressFrame(1.0f, LOCTEXT("ValidatingAsRead", "Validating the DNA3 image as read"));
	ImportAsRead(Source, MoveTemp(ImageBytes), ReadStart, Warn);
	return Source;
}

// LogDNA3Editor gets one line an asset imported (where it went, what it holds in numbers, the warnings counted
// by code), one Warning more where the image stored lacks a fragment its composition names, which is imported,
// not refused; every finding at Verbose alone.
bool UDNA3AssetFactory::ImportSource(const FDNA3ImportSource& Source, const UDNA3ImportOptions& Options, UDNA3Asset* Asset, FFeedbackContext* Warn, FDNA3ImportReport* Report)
{
	using namespace UE::DNA3Editor::Private;

	if (Report != nullptr)
	{
		*Report = FDNA3ImportReport();
	}
	if (Asset == nullptr || !Source.Image.IsValid())
	{
		return false;
	}
	TRACE_CPUPROFILER_EVENT_SCOPE(UDNA3AssetFactory::ImportSource);
	FScopedSlowTask Progress(3.0f, LOCTEXT("Importing", "Importing the DNA3 image"), true, Warn != nullptr ? *Warn : *GWarn);
	const auto Refused = [Warn, Asset](const FString& Line)
	{
		LogImportLine(Warn, ELogVerbosity::Error, Line, Asset);
		return false;
	};
	const double ImportStart = FPlatformTime::Seconds();
	const FString& Filename = Source.Filename;
	pma::MemoryResource* MemRes = FDNA3Module::Get().GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch);
	const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedAsRead = Source.Image->TryLock();
	const dna3::DNA& AsRead = LockedAsRead->GetDNA();

	const TArray<uint32> AssetIds = AssetIdsOf(AsRead);
	if (AssetIds.Num() == 0)
	{
		return Refused(FString::Printf(TEXT("%s: the image holds no fragment"), *Filename));
	}
	if (Options.AssetId != INDEX_NONE && !AssetIds.ContainsByPredicate([&Options](uint32 AssetId) { return static_cast<int64>(AssetId) == Options.AssetId; }))
	{
		return Refused(FString::Printf(TEXT("%s: the image holds no asset %lld (ids %s)"), *Filename, static_cast<long long>(Options.AssetId), *Join(AssetIds)));
	}
	if (AssetIds.Num() > 1 && Options.AssetId == INDEX_NONE)
	{
		return Refused(FString::Printf(TEXT("%s: the image holds %d assets (ids %s); a UDNA3Asset holds one, or those one composition of it names: UDNA3ImportOptions::AssetId names it"), *Filename, AssetIds.Num(), *Join(AssetIds)));
	}
	const uint32 TakenAssetId = Options.AssetId != INDEX_NONE ? static_cast<uint32>(Options.AssetId) : AssetIds[0];
	const n2io::PersistentId Composition = Options.Composition.GetId();
	const bool bComposed = !(Composition == n2io::PersistentId());
	if (bComposed && Composition.objectType().value != dna3::objects::Composition.value)
	{
		return Refused(FString::Printf(TEXT("%s: UDNA3ImportOptions::Composition names an object of type %u, which is no composition"), *Filename, static_cast<uint32>(Composition.objectType().value)));
	}
	if (bComposed && Options.FragmentIds.Num() > 0)
	{
		return Refused(FString::Printf(TEXT("%s: %s is taken with its DNA3 assets whole; UDNA3ImportOptions::FragmentIds names fragments (%s) beside it"), *Filename, *Describe(Composition), *Join(Options.FragmentIds)));
	}

	const TArray<uint32> ComposedAssetIds = bComposed && static_cast<uint32>(Composition.assetId()) == TakenAssetId ? UE::DNA3Module::GetCompositionAssetIds(LockedAsRead, Composition) : TArray<uint32>();
	if (bComposed && ComposedAssetIds.IsEmpty())
	{
		return Refused(FString::Printf(TEXT("%s: no fragment of asset %u holds %s"), *Filename, TakenAssetId, *Describe(Composition)));
	}

	// The image is stored as read where it holds the taken fragments alone, and extracted otherwise: the semantic
	// validation judges the image as stored alone, so a finding of an asset not taken refuses nothing.
	const FFragmentsFilter Taken(TakenAssetId, Options.FragmentIds, ComposedAssetIds);
	TArray<uint32> Absent = Options.FragmentIds;
	TArray<const dna3::Fragment*> Kept;
	for (const dna3::Fragment* Fragment : FragmentsOf(AsRead))
	{
		if (Taken.Keeps(Fragment->assetId(), Fragment->fragmentId()))
		{
			Absent.Remove(Fragment->fragmentId());
			Kept.Add(Fragment);
		}
	}
	if (Absent.Num() > 0)
	{
		return Refused(FString::Printf(TEXT("%s: the asset holds no fragment %s"), *Filename, *Join(Absent)));
	}
	// The bytes stored: the extraction's or the conversion's, else a copy of those as read, since the import as stored
	// alone sets the image's mark.
	const FDNA3Image& AsReadImage = *Source.Image;
	TArray<uint8> Changed;
	Progress.EnterProgressFrame(1.0f, LOCTEXT("Extracting", "Extracting the fragments and converting the coordinate system"));
	if (Kept.Num() != FragmentsOf(AsRead).Num())
	{
		TValueOrError<TArray<uint8>, dna3::Result> Extracted = ExtractFragments(AsReadImage.GetBytes(), Taken, MemRes);
		if (Extracted.HasError())
		{
			return Refused(FString::Printf(TEXT("%s: extracting the fragments refused: %s"), *Filename, UTF8_TO_TCHAR(dna3::statusName(Extracted.GetError().status))));
		}
		Changed = Extracted.StealValue();
	}

	// An extraction keeps each kept fragment's descriptor as it was.
	const FCoordinateConvention Convention = ConventionOf(Options.CoordinateSystem);
	if (!AreStoredIn(Kept, Convention))
	{
		Changed = ConvertCoordinateSystem(Filename, Changed.IsEmpty() ? AsReadImage.GetBytes() : TConstArrayView<uint8>(Changed), Convention, MemRes, Warn, Asset, Report);
		if (Changed.IsEmpty())
		{
			return false;
		}
	}

	Progress.EnterProgressFrame(1.0f, LOCTEXT("ValidatingAsStored", "Validating the DNA3 image as stored"));
	if (Changed.IsEmpty())
	{
		Changed = TArray<uint8>(AsReadImage.GetBytes());
	}
	const double StoredStart = FPlatformTime::Seconds();
	FDNA3ImportedImage AsStored = Import(FString::Printf(TEXT("%s: asset %u"), *Filename, TakenAssetId), TEXT("as stored"), MoveTemp(Changed), true, Warn, Asset);
	const double AsStoredSeconds = FPlatformTime::Seconds() - StoredStart;
	if (Report != nullptr)
	{
		*Report = AsStored.Report;
	}
	const TSharedPtr<FDNA3Image> Image = AsStored.Image;
	if (!Image.IsValid())
	{
		return false;
	}

	Progress.EnterProgressFrame(1.0f, LOCTEXT("Storing", "Storing the DNA3 image in the asset"));
	if (!Asset->Import(Image.ToSharedRef(), Composition))
	{
		return Refused(FString::Printf(TEXT("%s: the asset refuses the image"), *Filename));
	}
	const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedStored = Image->TryLock();
	const dna3::DNA& StoredDNA = LockedStored->GetDNA();
	UDNA3AssetImportData* ImportData = Asset->AssetImportData;
	const dna3::Fragment* Own = nullptr;
	for (const dna3::Fragment* Fragment : FragmentsOf(StoredDNA))
	{
		if (Fragment->assetId() == TakenAssetId)
		{
			Own = Fragment;
			break;
		}
	}
	// UDNA3Asset::Import took no image without a fragment of the taken asset.
	check(Own != nullptr);
	ImportData->FragmentIds = Options.FragmentIds;
	ImportData->CoordinateSystem = Options.CoordinateSystem;
	ImportData->CoordinateSystem.RotationSequence = static_cast<EDNA3RotationSequence>(Own->descriptor().rotationSequence());
	ImportData->DNA3Revision = TEXT(DNA3LIB_DNA3_REVISION);
	ImportData->ConvertedFrom = Source.ConvertedFrom;
	ImportData->DNA3ToolsRevision = Source.DNA3ToolsRevision;
	const FString Imported = DescribeImport(Source, *Asset, *Image, StoredDNA, TakenAssetId, Composition, AsStored.Report);
	UE_LOGF(LogDNA3Editor, Log, "%ls; %.0f ms", *Imported, (Source.ReadSeconds + FPlatformTime::Seconds() - ImportStart) * 1000.0);
	UE_LOGF(LogDNA3Editor, Verbose, "%ls: of the import's time %.0f ms in the validation as read and %.0f ms as stored", *Filename, Source.ValidationSeconds * 1000.0, AsStoredSeconds * 1000.0);
	if (bComposed)
	{
		const dna3algo::Completeness Completeness = dna3algo::compositionComplete(StoredDNA, Composition);
		if (Completeness != dna3algo::Completeness::Complete)
		{
			LogImportLine(Warn, ELogVerbosity::Warning, FString::Printf(TEXT("%s: %s is %s in %s: the image holds not every fragment it names"), *Filename, *Describe(Composition),
				Completeness == dna3algo::Completeness::Partial ? TEXT("partial") : TEXT("broken"), *Asset->GetPathName()), Asset);
		}
	}
	return true;
}

#undef LOCTEXT_NAMESPACE
