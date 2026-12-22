// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "DNA3Asset.h"

#include "DNA3AssetCustomVersion.h"
#include "DNA3AssetImportData.h"
#include "DNA3AssetTestSeam.h"
#include "DNA3BulkByteSource.h"
#include "DNA3CookCache.h"
#include "DNA3Image.h"
#include "DNA3ImageBulkData.h"
#include "DNA3ImageExtension.h"
#include "DNA3ImportReport.h"
#include "DNA3Module.h"
#include "DNA3VendoredRevisions.h"

#include "Containers/ArrayView.h"
#include "Containers/StringConv.h"
#include "HAL/IConsoleManager.h"
#include "HAL/LowLevelMemTracker.h"
#include "HAL/PlatformProperties.h"
#include "Misc/CoreMisc.h"
#include "Misc/DataValidation.h"
#include "Misc/ITransactionObjectAnnotation.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "Serialization/Archive.h"
#include "UObject/AssetRegistryTagsContext.h"
#include "UObject/LinkerSave.h"
#include "UObject/ObjectSaveContext.h"
#include "UObject/Package.h"
#include "ProfilingDebugging/ResourceSize.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UObjectHash.h"

#include <dna3/Fragment.h>
#include <dna3/views/Descriptor.h>
#include <n2io/Image.h>
#include <n2io/Manifest.h>

#if WITH_EDITOR
#include "Cooker/CookDependency.h"
#include "Cooker/CookDependencyContext.h"
#include "Cooker/CookEvents.h"
#include "Hash/Blake3.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "Logging/MessageLog.h"
#include "Misc/UObjectToken.h"
#include "Serialization/CompactBinary.h"
#include "Serialization/CompactBinaryWriter.h"
#endif

#include UE_INLINE_GENERATED_CPP_BY_NAME(DNA3Asset)

#define LOCTEXT_NAMESPACE "DNA3Asset"

namespace UE::DNA3Module::Private
{
#if WITH_EDITOR
	static TAutoConsoleVariable<bool> CVarStreamInEditor(
		TEXT("a.RigLogic5.StreamInEditor"),
		false,
		TEXT("Whether a DNA3 asset an editor loads hands out a streamed image, as in a game: its inline units gated, no payload read.\n")
		TEXT("What a save stores does not change. For trials of streaming in the editor."),
		ECVF_Default);
#endif

	// Whether a loaded image is handed out streamed. A cook commandlet validates and creates the stored layout of the whole image:
	// it streams none. Game thread.
	static bool StreamsImages()
	{
#if WITH_EDITOR
		return CVarStreamInEditor.GetValueOnGameThread() && !IsRunningCookCommandlet();
#else
		return true;
#endif
	}

#if WITH_EDITOR
	// A cook validates and cooks a whole image alone: a streamed one, handed out outside the cook commandlet, holds units
	// no validation read.
	static const TCHAR* DescribeStreamedCookRefusal()
	{
		return TEXT("the editor streams its image, and a cook validates and cooks a whole image alone");
	}
#endif

	// A file version as its generation and its major revision.
	static FString DescribeFileVersion(uint32 Version)
	{
		return FString::Printf(TEXT("%u.%u"), Version >> 16, Version & 0xFFFFu);
	}

	static FString DescribeUnitLayoutRefusal(dna3::Result Result)
	{
		return FString::Printf(TEXT("the stored image fails the unit layout gate: %hs"), dna3::statusName(Result.status));
	}

	// The sentence of a verdict FDNA3Image::Load gave no image with.
	static FString DescribeLoadRefusal(dna3::Result Result)
	{
		switch (Result.status)
		{
		case dna3::Status::NewerFileVersion:
			return FString::Printf(TEXT("the stored image is at file version %s, above the %s this build reads; open the asset with a build that reads it"),
				*DescribeFileVersion(static_cast<uint32>(Result.data)), *DescribeFileVersion(static_cast<uint32>(dna3::FileVersion::latest)));
		case dna3::Status::OlderFileVersion:
			return FString::Printf(TEXT("the stored image is at file version %s, below the %s this build reads"),
				*DescribeFileVersion(static_cast<uint32>(Result.data)), *DescribeFileVersion(static_cast<uint32>(dna3::FileVersion::latest)));
		case dna3::Status::InvalidHeader:
		case dna3::Status::CorruptManifest:
			return FString::Printf(TEXT("the stored image fails the load gates (Header, IndexTable): %hs"), dna3::statusName(Result.status));
		default:
			return FString::Printf(TEXT("the stored image does not load: %hs"), dna3::statusName(Result.status));
		}
	}

#if WITH_EDITORONLY_DATA
	static FString ToFString(n2io::Buffer<const char> Text)
	{
		const int32 Length = static_cast<int32>(Text.length());
		if (Length == 0)
		{
			return FString();
		}
		const FUTF8ToTCHAR Converted(Text.data(), Length);
		return FString::ConstructFromPtrSize(Converted.Get(), Converted.Length());
	}

	// What an image holds of the DNA3 asset it is of, as AssetImportData records it: the content browser's six tags.
	struct FCapturedImage
	{
		uint32 DatabaseId = 0;
		uint32 AssetId = 0;
		FString DatabaseName;
		FString AssetName;
		uint32 NumLODs = 0;
		uint32 NumFragments = 0;
	};

	// What Locked's whole image holds under Composition; none where no fragment is of the asset it names.
	static TOptional<FCapturedImage> CaptureImage(const FDNA3LockedImage& Locked, n2io::PersistentId Composition)
	{
		const av::ArrayView<const dna3::Fragment* const> FragmentViews = Locked.GetDNA().fragments();
		if (FragmentViews.size() == 0)
		{
			return {};
		}
		const n2io::AssetId OwnAssetId = Composition == n2io::PersistentId() ? FragmentViews[0]->assetId() : Composition.assetId();
		const dna3::Fragment* Own = nullptr;
		uint32 NumLODs = 0;
		for (const dna3::Fragment* Fragment : FragmentViews)
		{
			if (Fragment->assetId() == OwnAssetId)
			{
				Own = Own != nullptr ? Own : Fragment;
				NumLODs = FMath::Max(NumLODs, static_cast<uint32>(Fragment->descriptor().numLODs()));
			}
		}
		if (Own == nullptr)
		{
			return {};
		}
		FCapturedImage Captured;
		Captured.DatabaseId = static_cast<uint32>(Own->databaseId());
		Captured.AssetId = static_cast<uint32>(OwnAssetId);
		Captured.DatabaseName = ToFString(Own->descriptor().databaseName());
		Captured.AssetName = ToFString(Own->descriptor().assetName());
		Captured.NumLODs = NumLODs;
		Captured.NumFragments = static_cast<uint32>(FragmentViews.size());
		return Captured;
	}
#endif

#if WITH_EDITOR
	// What a transaction records of the asset's image in place of its bytes: in memory alone, so nothing of it is
	// serialized or referenced. Default-constructed - the engine's DefaultInstance - it holds no bulk data and hands
	// nothing back.
	class FImageAnnotation final : public ITransactionObjectAnnotation
	{
	public:
		FImageAnnotation() = default;

		FImageAnnotation(const TSharedPtr<FDNA3Image>& InImage, const TSharedRef<FDNA3ImageBulkData>& InBulkData)
			: Image(InImage)
			, BulkData(InBulkData)
		{
		}

		virtual void AddReferencedObjects(FReferenceCollector& Collector) override
		{
		}

		virtual void Serialize(FArchive& Ar) override
		{
		}

		TSharedPtr<FDNA3Image> Image;
		TSharedPtr<FDNA3ImageBulkData> BulkData;
	};
#endif
}

UDNA3Asset::UDNA3Asset() :
	MinLOD(FDNA3AssetSettings().MinLOD),
	MaxLOD(FDNA3AssetSettings().MaxLOD),
	BulkData(MakeShared<FDNA3ImageBulkData>())
{
}

UDNA3Asset::UDNA3Asset(FVTableHelper& Helper) :
	Super(Helper),
	MinLOD(FDNA3AssetSettings().MinLOD),
	MaxLOD(FDNA3AssetSettings().MaxLOD),
	BulkData(MakeShared<FDNA3ImageBulkData>())
{
}

#if WITH_EDITOR
bool UDNA3Asset::Import(const TSharedRef<FDNA3Image>& InImage, n2io::PersistentId InComposition)
{
	using namespace UE::DNA3Module::Private;

	const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> Locked = InImage->TryLock();
	// What an asset takes is never named invalid later: the one admission gate, and what makes the typed reads below and
	// every reader the image is handed out to safe. No streamed image bears the mark.
	if (!Locked.IsValid() || !Locked->IsFullyValidated())
	{
		return false;
	}
	const av::ArrayView<const dna3::Fragment* const> FragmentViews = Locked->GetDNA().fragments();
	if (FragmentViews.size() == 0)
	{
		return false;
	}
	// The DNA3 assets the asset may hold fragments of, the one it is of first: the first fragment's, or
	// those the composition names, none where no fragment holds it.
	const TArray<uint32> Held = InComposition == n2io::PersistentId()
		? TArray<uint32>({static_cast<uint32>(FragmentViews[0]->assetId())})
		: UE::DNA3Module::GetCompositionAssetIds(Locked, InComposition);
	if (Held.IsEmpty())
	{
		return false;
	}
	for (const dna3::Fragment* Fragment : FragmentViews)
	{
		if (!Held.Contains(static_cast<uint32>(Fragment->assetId())))
		{
			return false;
		}
	}
	// Every save creates the stored layout of the image. Defence: Load's IndexTable gate leaves an image whose units lie inside it,
	// disjoint and ascending, so of Create's refusals only more ranges than a load reads can come here.
	if (!FDNA3ImageBulkData::Create(*InImage).IsValid())
	{
		return false;
	}

	Modify();
	if (AssetImportData == nullptr)
	{
		AssetImportData = NewObject<UDNA3AssetImportData>(this);
	}
	// Flagged here, not where it is made: an import data saved without the flag loads without it.
	if (HasAnyFlags(RF_Transactional))
	{
		AssetImportData->SetFlags(RF_Transactional);
		AssetImportData->Modify();
	}
	Composition = FDNA3PersistentId(InComposition);
	NotifyImageReplaced();
	BulkData = MakeShared<FDNA3ImageBulkData>();
	ReplaceImage(InImage);
	// The gates above hold a fragment of the asset the composition names.
	const FCapturedImage Captured = CaptureImage(Locked, InComposition).GetValue();
	AssetImportData->DatabaseId = Captured.DatabaseId;
	AssetImportData->AssetId = Captured.AssetId;
	AssetImportData->DatabaseName = Captured.DatabaseName;
	AssetImportData->AssetName = Captured.AssetName;
	AssetImportData->NumLODs = Captured.NumLODs;
	AssetImportData->NumFragments = Captured.NumFragments;
	return true;
}
#endif

void UDNA3Asset::InitializeImage()
{
	using namespace UE::DNA3Module::Private;

	TRACE_CPUPROFILER_EVENT_SCOPE(UDNA3Asset::InitializeImage);
	LLM_SCOPE_BYTAG(Animation_RigLogic5);
	check(IsInGameThread());
	ReplaceImage(nullptr);
	// The class default object holds no image and is not validated.
	if (HasAnyFlags(RF_ClassDefaultObject))
	{
		return;
	}
	dna3::Result Result(dna3::Status::LoadFailed, 0);
	FString LoadError;
	TSharedPtr<FDNA3Image> Loaded;
	if (!BulkData->GetLoadError().IsEmpty())
	{
		LoadError = BulkData->GetLoadError();
	}
	else
	{
		FDNA3Module& Module = FDNA3Module::Get();
		const TSharedRef<FDNA3MemoryResources>& MemoryResources = Module.GetMemoryResources();
		// Loaded as the load gave it and an editor package's schema fingerprint gate passes it, or none with the refusal,
		// ahead of every read of a unit. A cooked package's fingerprint is its rig's to read.
		const bool bGatesSchemaFingerprint = SchemaFingerprint.IsSet() && !bLoadedFromCookedPackage;
		const auto GateLoad = [this, &Module, bGatesSchemaFingerprint, &Loaded, &Result, &LoadError]()
		{
			if (!Loaded.IsValid())
			{
				LoadError = DescribeLoadRefusal(Result);
				return;
			}
			if (!bGatesSchemaFingerprint)
			{
				return;
			}
			const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> Locked = Loaded->TryLock();
			for (const dna3::Fragment* Fragment : Locked->GetDNA().fragments())
			{
				const dna3::FileVersion FileVersion = Fragment->fileVersion();
				if (!UE::DNA3Module::PassesSchemaFingerprintGate(SchemaFingerprint.GetValue(), FileVersion))
				{
					Loaded.Reset();
					Result = dna3::Result(dna3::Status::LoadFailed, 0);
					LoadError = FString::Printf(TEXT("the stored image is at file version %s and was written under DNA3 unit declarations (schema fingerprint %llu) this build does not read at that version (%llu)"),
						*DescribeFileVersion(static_cast<uint32>(FileVersion)), static_cast<unsigned long long>(SchemaFingerprint.GetValue()),
						static_cast<unsigned long long>(Module.SchemaFingerprint()));
					return;
				}
			}
		};
		// Loaded as the unit layout gate over Gated's units (null: every one) passes it, or none with the refusal.
		const auto GateUnitLayout = [&Loaded, &Result, &LoadError](const n2io::ImageFilter* Gated)
		{
			Result = Loaded->TryLock()->GetDNA().validate(dna3::ValidationTier::UnitLayout, Gated);
			if (!Result)
			{
				Loaded.Reset();
				LoadError = DescribeUnitLayoutRefusal(Result);
			}
		};
		// An editor reads the whole image, gates every unit and hands it out. One that streams, as a game, reads
		// no payload and gates the inline units alone.
		// A cooked package that left units out does not read whole.
		const bool bStream = StreamsImages() || !BulkData->HoldsEveryByte();
#if WITH_EDITOR
		if (!bStream)
		{
			TOptional<TArray<uint8>> Bytes = BulkData->ReadWhole();
			if (!Bytes.IsSet())
			{
				LoadError = TEXT("the stored image does not read from its package");
			}
			else
			{
				TValueOrError<TSharedRef<FDNA3Image>, dna3::Result> Whole = FDNA3Image::Load(MoveTemp(Bytes.GetValue()), MemoryResources);
				Loaded = Whole.HasValue() ? TSharedPtr<FDNA3Image>(Whole.StealValue()) : nullptr;
				Result = Whole.HasError() ? Whole.GetError() : dna3::Result(dna3::Status::Ok, 0);
				GateLoad();
				if (LoadError.IsEmpty())
				{
					GateUnitLayout(nullptr);
				}
			}
		}
#endif
		if (bStream)
		{
			const n2io::ImageFilter* InlineUnits = &Module.GetInlineUnits();
			TValueOrError<TSharedRef<FDNA3Image>, dna3::Result> Streamed = FDNA3Image::Load(BulkData->GetFirstInlineRange(), MakeUnique<FDNA3BulkByteSource>(BulkData), MemoryResources);
			Loaded = Streamed.HasValue() ? TSharedPtr<FDNA3Image>(Streamed.StealValue()) : nullptr;
			Result = Streamed.HasError() ? Streamed.GetError() : dna3::Result(dna3::Status::Ok, 0);
			GateLoad();
			if (LoadError.IsEmpty())
			{
				LoadError = BulkData->GateUnitExtents();
				if (!LoadError.IsEmpty())
				{
					Loaded.Reset();
					Result = dna3::Result(dna3::Status::LoadFailed, 0);
				}
			}
			if (LoadError.IsEmpty())
			{
				// The inline units arrive from memory, inside the fetch, which triggers its event there.
				FDNA3ImageLock<UE::DNA3Module::FMutableResidency> Locked = Loaded->TryLockToFetch();
				const UE::Tasks::FTaskEvent InlineFetched(UE_SOURCE_LOCATION);
				Locked.ExpectFetch(InlineFetched).Fetch(InlineUnits, InlineFetched);
				if (!InlineFetched.IsCompleted() || Locked.Commit() != n2io::ReadResult::Status::Done)
				{
					Loaded.Reset();
					Result = dna3::Result(dna3::Status::LoadFailed, 0);
					LoadError = TEXT("the stored image's inline data does not hold its fragments' inline units");
				}
			}
			if (LoadError.IsEmpty())
			{
				GateUnitLayout(InlineUnits);
			}
			// Behind the manifest's gate, ahead of the image's hand-out and of the release, which leaves the walk no manifest.
			if (Loaded.IsValid())
			{
				Loaded->bHoldsEveryRigUnit = BulkData->HoldsEveryRigUnit(Module.GetImageExtension());
			}
			if (Loaded.IsValid() && FPlatformProperties::RequiresCookedData())
			{
				BulkData->ReleaseInlineData();
			}
		}
		// What a cook or a reimport fixes; a build that reads the bytes fixes a newer file version.
		if (!Loaded.IsValid() && Result.status != dna3::Status::NewerFileVersion)
		{
			LoadError += FDNA3ImageBulkData::WhatFixesIt();
		}
	}
	if (!Loaded.IsValid())
	{
		UE_LOGF(LogDNA3, Error, "%ls: %ls", *GetPathName(), *LoadError);
#if WITH_EDITOR
		// The person's channel: the editor's load errors, behind a token of the asset. The line above is the log's own.
		FMessageLog LoadErrors(TEXT("LoadErrors"));
		LoadErrors.SuppressLoggingToOutputLog(true);
		LoadErrors.Error()
			->AddToken(FUObjectToken::Create(this))
			->AddToken(FTextToken::Create(FText::FromString(LoadError)));
#endif
	}
	// The stored pieces of a whole image are released: one image in memory.
	else if (!Loaded->IsStreamed())
	{
		BulkData = MakeShared<FDNA3ImageBulkData>();
	}
	ReplaceImage(Loaded);
}

void UDNA3Asset::ReplaceImage(const TSharedPtr<FDNA3Image>& InImage)
{
	if (Image == InImage)
	{
		return;
	}
#if WITH_EDITOR
	ReplacedImages.RemoveAll([](const TWeakPtr<const FDNA3Image>& Replaced) { return !Replaced.IsValid(); });
	if (Image.IsValid() && Image->IsStreamed())
	{
		ReplacedImages.Add(Image);
	}
	// A layout of the image before is not the one a save of this image stores.
	SavedLayouts.Reset();
#endif
	Image = InImage;
	NotifyImageReplaced();
}

void UDNA3Asset::NotifyImageReplaced()
{
	if (!IsInGameThread())
	{
		return;
	}
	const FDNA3Module* Module = FDNA3Module::GetIfLoaded();
	if (const IDNA3ImageExtension* ImageExtension = Module != nullptr ? Module->GetImageExtension() : nullptr)
	{
		ImageExtension->OnImageReplaced(*this);
	}
}

TSharedPtr<const FDNA3Image> UDNA3Asset::GetImage() const
{
	check(IsInGameThread());
	return Image;
}

TSharedPtr<FDNA3Image> UDNA3Asset::GetImage()
{
	check(IsInGameThread());
	return Image;
}

n2io::PersistentId UDNA3Asset::GetComposition() const
{
	return Composition.GetId();
}

const TArray<uint8>& UDNA3Asset::GetCookedConfiguration() const
{
	return CookedConfiguration;
}

TOptional<uint64> UDNA3Asset::GetSchemaFingerprint() const
{
	return SchemaFingerprint;
}

FDNA3AssetSettings::FDNA3AssetSettings(const FPerPlatformInt& InMinLOD, const FPerPlatformInt& InMaxLOD, const FPerPlatformInt& InResidencyPolicy, const FPerPlatformInt& InEvictionPolicy,
	const FPerPlatformInt& InReadAheadPolicy, FName Platform)
{
#if WITH_EDITOR
	const auto ValueOf = [Platform](const FPerPlatformInt& Value) { return Value.GetValueForPlatform(Platform); };
#else
	const auto ValueOf = [](const FPerPlatformInt& Value) { return Value.Default; };
#endif
	MinLOD = ValueOf(InMinLOD);
	MaxLOD = ValueOf(InMaxLOD);
	ResidencyPolicy = ValueOf(InResidencyPolicy) == static_cast<int32>(EDNA3ResidencyPolicy::Eager) ? EDNA3ResidencyPolicy::Eager : EDNA3ResidencyPolicy::OnDemand;
	EvictionPolicy = ValueOf(InEvictionPolicy) == static_cast<int32>(EDNA3EvictionPolicy::WhenUnused) ? EDNA3EvictionPolicy::WhenUnused : EDNA3EvictionPolicy::Never;
	ReadAheadPolicy = ValueOf(InReadAheadPolicy) == static_cast<int32>(EDNA3ReadAheadPolicy::WhenMeshStreams) ? EDNA3ReadAheadPolicy::WhenMeshStreams : EDNA3ReadAheadPolicy::Never;
}

FDNA3AssetSettings UDNA3Asset::SettingsOf(FName Platform) const
{
	FDNA3AssetSettings Settings;
	const IDNA3ImageExtension* ImageExtension = FDNA3Module::Get().GetImageExtension();
	if ((!bOverrideLODLimit || !bOverrideResidency) && ImageExtension != nullptr)
	{
		Settings = ImageExtension->GetProjectSettings(Platform);
	}
	const FDNA3AssetSettings Own(MinLOD, MaxLOD, ResidencyPolicy, EvictionPolicy, ReadAheadPolicy, Platform);
	if (bOverrideLODLimit)
	{
		Settings.MinLOD = Own.MinLOD;
		Settings.MaxLOD = Own.MaxLOD;
	}
	if (bOverrideResidency)
	{
		Settings.ResidencyPolicy = Own.ResidencyPolicy;
		Settings.EvictionPolicy = Own.EvictionPolicy;
		Settings.ReadAheadPolicy = Own.ReadAheadPolicy;
	}
	return Settings;
}

EDNA3ResidencyPolicy UDNA3Asset::GetResidencyPolicy() const
{
	return SettingsOf(FName(FPlatformProperties::IniPlatformName())).ResidencyPolicy;
}

EDNA3EvictionPolicy UDNA3Asset::GetEvictionPolicy() const
{
	return SettingsOf(FName(FPlatformProperties::IniPlatformName())).EvictionPolicy;
}

EDNA3ReadAheadPolicy UDNA3Asset::GetReadAheadPolicy() const
{
	return SettingsOf(FName(FPlatformProperties::IniPlatformName())).ReadAheadPolicy;
}

FDNA3LODLimit UDNA3Asset::GetLODLimit() const
{
	check(IsInGameThread());
	const FDNA3AssetSettings Settings = SettingsOf(FName(FPlatformProperties::IniPlatformName()));
	const int32 Min = Settings.MinLOD;
	const int32 Max = Settings.MaxLOD;
	FDNA3LODLimit Limit;
	Limit.Min = static_cast<uint32>(FMath::Max(Min, 0));
	Limit.Max = static_cast<uint32>(FMath::Max(Max, 0));
	Limit.bHeldToTheRig = Min < 0 || Max < 0;
	return Limit;
}

void UDNA3Asset::Serialize(FArchive& Ar)
{
	LLM_SCOPE_BYTAG(Animation_RigLogic5);
	const bool bCookSave = Ar.IsSaving() && Ar.IsCooking() && !Ar.IsObjectReferenceCollector();
	// A cooked package's layout is the number in its own bytes, never a stamp of the package: every pass of a cook's save
	// (its reference collectors too) writes it and a cooked load reads it, and neither asks the archive. Only an editor
	// package's archive declares the stamp, ahead of the read of it the engine requires of a saving archive.
	const bool bCookedForm = (Ar.IsSaving() && Ar.IsCooking()) || Ar.IsLoadingFromCookedPackage();
	if (!bCookedForm)
	{
		Ar.UsingCustomVersion(FDNA3AssetCustomVersion::GUID);
	}
	if (bCookSave && !Image.IsValid())
	{
		Ar.SetError();
	}
#if WITH_EDITOR
	// What the cook's PreSave for the archive's target made of a whole image: read here, never made.
	TSharedPtr<FDNA3ImageBulkData> CookedLayout;
	TArray<uint8> SavedConfiguration;
	bool bCookRefused = false;
	const FSavedLayout* Prepared = bCookSave ? SavedLayouts.Find(Ar.CookingTarget()) : nullptr;
	if (bCookSave && Image.IsValid() && Image->IsStreamed())
	{
		UE_LOGF(LogDNA3, Error, "%ls: the image is not cooked: %ls", *GetPathName(), UE::DNA3Module::Private::DescribeStreamedCookRefusal());
		bCookRefused = true;
	}
	else if (bCookSave && Image.IsValid())
	{
		const FString* Refusal = !CookRefusal.IsEmpty() ? &CookRefusal : Prepared != nullptr && !Prepared->Refusal.IsEmpty() ? &Prepared->Refusal : nullptr;
		if (ValidatedImage.Pin() != Image || (Refusal == nullptr && Prepared == nullptr))
		{
			UE_LOGF(LogDNA3, Error, "%ls: the image is not cooked: no PreSave of the cook for its target platform prepared it", *GetPathName());
			bCookRefused = true;
		}
		else if (Refusal != nullptr)
		{
			UE_LOGF(LogDNA3, Error, "%ls: the image is not cooked: %ls", *GetPathName(), **Refusal);
			bCookRefused = true;
		}
		else
		{
			CookedLayout = Prepared->Layout;
			SavedConfiguration = Prepared->CookedConfiguration;
		}
	}
	if (bCookRefused)
	{
		Ar.SetError();
	}
#endif
	Super::Serialize(Ar);
	// The transaction's annotation holds the image: an undo hands it back with no read and no gate. An archive that is
	// not persistent, a copy of the properties, writes no bulk data and so would read back none.
	if (Ar.IsTransacting() || (!Ar.IsPersistent() && !Ar.IsCountingMemory()))
	{
		return;
	}
	if (Ar.IsLoading())
	{
		CookedConfiguration.Reset();
		SchemaFingerprint.Reset();
		bLoadedFromCookedPackage = Ar.IsLoadingFromCookedPackage();
	}
	// A cooked package names its layout first; a package cooked without version stamps answers the archive's custom
	// version with the running build's latest, so a cooked load reads the number here alone. Behind a number this build
	// knows the fingerprint is read, and behind it the configuration and the settings of a cooked package of the latest
	// alone. The bulk data's load refuses a cooked package of any other number, and any package of a number this build
	// does not know, and reads nothing: an unknown number is read no further than itself, an older cooked one no further
	// than its fingerprint. The number names the wrapper, the fingerprint behind it the unit declarations: InitializeImage's gate
	// refuses an editor package naming another at the running file version; a cooked one reads on, and a rig of the
	// asset restores no compiled unit.
	int32 Layout = FDNA3AssetCustomVersion::LatestVersion;
	if (!bCookedForm)
	{
		Layout = Ar.CustomVer(FDNA3AssetCustomVersion::GUID);
	}
	else
	{
		if (Ar.IsLoading())
		{
			Layout = INDEX_NONE;
		}
		Ar << Layout;
	}
	if (!Ar.IsError() && Layout >= FDNA3AssetCustomVersion::InitialVersion && Layout <= FDNA3AssetCustomVersion::LatestVersion)
	{
		// A load reads the value over it: only a save asks the module, a cook's possibly on a save worker.
		uint64 Declarations = Ar.IsLoading() ? 0u : FDNA3Module::Get().SchemaFingerprint();
		Ar << Declarations;
		if (Ar.IsLoading() && !Ar.IsError())
		{
			SchemaFingerprint = Declarations;
		}
		if (bCookedForm && Layout == FDNA3AssetCustomVersion::LatestVersion)
		{
			// The configuration's length in one byte, 0 for none, then its bytes.
#if WITH_EDITOR
			TArray<uint8> Configuration = MoveTemp(SavedConfiguration);
#else
			TArray<uint8> Configuration;
#endif
			check(Configuration.Num() <= MAX_uint8);
			uint8 NumBytes = static_cast<uint8>(Configuration.Num());
			Ar << NumBytes;
			if (Ar.IsLoading())
			{
				Configuration.SetNumZeroed(NumBytes);
			}
			if (NumBytes > 0)
			{
				Ar.Serialize(Configuration.GetData(), NumBytes);
			}
			if (Ar.IsLoading() && !Ar.IsError())
			{
				CookedConfiguration = MoveTemp(Configuration);
			}
			// The cook's settings resolved for its target, as int32, int32, uint8, uint8, uint8: a cooked game holds no project
			// default by platform and no platform map, so it takes them as the asset's own.
#if WITH_EDITOR
			FDNA3AssetSettings Settings = Prepared != nullptr ? Prepared->Settings : FDNA3AssetSettings();
#else
			FDNA3AssetSettings Settings;
#endif
			uint8 Residency = static_cast<uint8>(Settings.ResidencyPolicy);
			uint8 Eviction = static_cast<uint8>(Settings.EvictionPolicy);
			uint8 ReadAhead = static_cast<uint8>(Settings.ReadAheadPolicy);
			Ar << Settings.MinLOD << Settings.MaxLOD << Residency << Eviction << ReadAhead;
			if (Ar.IsLoading() && !Ar.IsError())
			{
				MinLOD = FPerPlatformInt(Settings.MinLOD);
				MaxLOD = FPerPlatformInt(Settings.MaxLOD);
				ResidencyPolicy = FPerPlatformDNA3ResidencyPolicy(static_cast<EDNA3ResidencyPolicy>(Residency));
				EvictionPolicy = FPerPlatformDNA3EvictionPolicy(static_cast<EDNA3EvictionPolicy>(Eviction));
				ReadAheadPolicy = FPerPlatformDNA3ReadAheadPolicy(static_cast<EDNA3ReadAheadPolicy>(ReadAhead));
				bOverrideLODLimit = true;
				bOverrideResidency = true;
			}
		}
	}
	// A load or a reload replaces the bytes under the image read from them.
	if (Ar.IsLoading())
	{
		ReplaceImage(nullptr);
		BulkData = MakeShared<FDNA3ImageBulkData>();
		BulkData->Serialize(Ar, this, Layout);
		// A package's load and a duplicate's, which may run off the game thread, initialize in the PostLoad that
		// follows them.
		if (!HasAnyFlags(RF_NeedPostLoad) && IsInGameThread())
		{
			InitializeImage();
		}
		return;
	}
	// A collector and a count of memory create no stored layout.
	if (!Image.IsValid() || Image->IsStreamed() || Ar.IsObjectReferenceCollector() || Ar.IsCountingMemory())
	{
		BulkData->Serialize(Ar, this, Layout);
		return;
	}
	TSharedPtr<FDNA3ImageBulkData> StoredLayout;
#if WITH_EDITOR
	if (bCookRefused)
	{
		return;
	}
	if (bCookSave)
	{
		StoredLayout = CookedLayout;
	}
	else
	{
		// A linker reads the payloads it serialized behind Serialize, so its pass writes the layout SavedLayouts keeps.
		const bool bThroughLinker = Cast<FLinkerSave>(Ar.GetLinker()) != nullptr;
		StoredLayout = bThroughLinker ? SavedLayouts.FindRef(nullptr).Layout : nullptr;
		if (!StoredLayout.IsValid())
		{
			StoredLayout = FDNA3ImageBulkData::Create(*Image);
			if (bThroughLinker)
			{
				SavedLayouts.Add(nullptr, FSavedLayout{StoredLayout, TArray<uint8>()});
			}
		}
	}
#else
	StoredLayout = FDNA3ImageBulkData::Create(*Image);
#endif
	if (!StoredLayout.IsValid())
	{
		// Import refused such an image, and a load gave none.
		UE_LOGF(LogDNA3, Error, "%ls: no stored layout is made of the image: the save stores nothing", *GetPathName());
		Ar.SetError();
		return;
	}
	StoredLayout->Serialize(Ar, this, Layout);
}

void UDNA3Asset::PreSave(FObjectPreSaveContext SaveContext)
{
	Super::PreSave(SaveContext);
	// The save writes the package the reads in flight read: they land first, answered later by the image's holder.
	if (Image.IsValid())
	{
		Image->WaitForFetch();
	}
#if WITH_EDITOR
	for (const TWeakPtr<const FDNA3Image>& Replaced : ReplacedImages)
	{
		if (const TSharedPtr<const FDNA3Image> Standing = Replaced.Pin())
		{
			Standing->WaitForFetch();
		}
	}
	const ITargetPlatform* const Target = SaveContext.GetTargetPlatform();
	SavedLayouts.Remove(Target);
	if (!SaveContext.IsCooking())
	{
		return;
	}
	// A refused image is not cooked: its Serialize fails the save with the refusal.
	TOptional<FSavedLayout> Prepared = PrepareCook(Target);
	if (Prepared.IsSet())
	{
		SavedLayouts.Add(Target, MoveTemp(*Prepared));
	}
#endif
}

#if WITH_EDITOR
TOptional<UDNA3Asset::FSavedLayout> UDNA3Asset::PrepareCook(const ITargetPlatform* Target)
{
	// Every cooked package carries its target's resolved settings, whatever image it holds.
	const FString Platform = Target != nullptr ? Target->IniPlatformName() : FString();
	const FDNA3AssetSettings Settings = SettingsOf(FName(*Platform));
	if (!Image.IsValid())
	{
		return FSavedLayout{nullptr, TArray<uint8>(), FString(), Settings};
	}
	if (Image->IsStreamed())
	{
		return FSavedLayout{nullptr, TArray<uint8>(), UE::DNA3Module::Private::DescribeStreamedCookRefusal(), Settings};
	}
	TRACE_CPUPROFILER_EVENT_SCOPE(UDNA3Asset::PrepareCook);
	ValidateForCook();
	if (!CookRefusal.IsEmpty())
	{
		return {};
	}
	if (Settings.MinLOD > Settings.MaxLOD)
	{
		return FSavedLayout{nullptr, TArray<uint8>(), FString::Printf(TEXT("its Minimum LOD for %s, %d, is coarser than its Maximum LOD, %d"), *Platform, Settings.MinLOD, Settings.MaxLOD), Settings};
	}
	const IDNA3ImageExtension* ImageExtension = FDNA3Module::Get().GetImageExtension();
	// The key, and with it the source image's hash, is taken once a save, here.
	TValueOrError<TSharedPtr<FDNA3ImageBulkData>, FString> Layout = CreateCookedLayout(Target, UE::DNA3Module::Private::CookKeyOf(CookKeyInputs(Target)));
	if (Layout.HasError())
	{
		return FSavedLayout{nullptr, TArray<uint8>(), Layout.StealError(), Settings};
	}
	return FSavedLayout{Layout.StealValue(), ImageExtension != nullptr ? ImageExtension->GetCookedConfiguration(Target) : TArray<uint8>(), FString(), Settings};
}

FString UDNA3Asset::PreflightCook(const ITargetPlatform* Target)
{
	check(IsInGameThread());
	// What a cook's Serialize fails the save with, in its order: no image, the validation's refusal, then the prepared one.
	if (!Image.IsValid())
	{
		return TEXT("it holds no image");
	}
	const TOptional<FSavedLayout> Prepared = PrepareCook(Target);
	if (!Prepared.IsSet())
	{
		return CookRefusal;
	}
	return Prepared->Refusal;
}

void UDNA3Asset::ValidateForCook()
{
	if (ValidatedImage.Pin() == Image)
	{
		return;
	}
	CookRefusal.Reset();
	// The image's own DNA, no copy: a whole image hands out a locked image whenever asked, and its load gates held at its load.
	const FDNA3ImportReport Report = UE::DNA3Module::ValidateForImport(Image->TryLock());
	if (Report.Refusal != EDNA3ImportRefusal::None)
	{
		const TCHAR* Gate = Report.Refusal == EDNA3ImportRefusal::Semantic ? TEXT("the semantic validation")
			: Report.Refusal == EDNA3ImportRefusal::Structural ? TEXT("the structural validation gates") : TEXT("the load gates");
		CookRefusal = FString::Printf(TEXT("it fails %s: %s%s%s"), Gate, *Report.Verdict,
			Report.FirstError.IsEmpty() ? TEXT("") : TEXT("; the first error: "), *Report.FirstError);
	}
	ValidatedImage = Image;
}

TArray<FString> UDNA3Asset::CookKeyInputs(const ITargetPlatform* Target) const
{
	const FDNA3Module& Module = FDNA3Module::Get();
	const IDNA3ImageExtension* ImageExtension = Module.GetImageExtension();
	const TConstArrayView<uint8> Bytes = Image->GetBytes();
	const FBlake3Hash Source = FBlake3::HashBuffer(Bytes.GetData(), static_cast<uint64>(Bytes.Num()));
	return {
		FString::Printf(TEXT("Source=%ls"), *BytesToHex(Source.GetBytes(), static_cast<int32>(sizeof(FBlake3Hash::ByteArray)))),
		FString::Printf(TEXT("Composition=%llu:%llu"), static_cast<unsigned long long>(Composition.Hi), static_cast<unsigned long long>(Composition.Lo)),
		FString::Printf(TEXT("Platform=%ls"), Target != nullptr ? *Target->PlatformName() : TEXT("")),
		FString::Printf(TEXT("N2IO=%hs"), DNA3LIB_N2IO_REVISION),
		FString::Printf(TEXT("DNA3=%hs"), DNA3LIB_DNA3_REVISION),
		FString::Printf(TEXT("Declarations=%llu"), static_cast<unsigned long long>(Module.SchemaFingerprint())),
		FString::Printf(TEXT("Extension=%ls"), ImageExtension != nullptr ? *ImageExtension->GetCookKey(Target) : TEXT("")),
	};
}

namespace UE::DNA3Module::Private
{
	// What a cook for Target keeps of an asset whose CookedContent is Stated: Everything for no target and for one that
	// ReadsWhatAnEditorReads, whatever Stated names; else Stated's value for Target's platform, Runtime where it names no
	// level. The one place that asks.
	static EDNA3CookedContent CookedContentOf(const ITargetPlatform* Target, const FPerPlatformDNA3CookedContent& Stated)
	{
		if (Target == nullptr || ReadsWhatAnEditorReads(Target->RequiresCookedData(), Target->AllowsEditorObjects()))
		{
			return EDNA3CookedContent::Everything;
		}
		// By value, not by order: the levels are stored values, appended in no order of what they keep.
		switch (Stated.GetValueForPlatform(*Target->IniPlatformName()))
		{
		case static_cast<int32>(EDNA3CookedContent::Everything):
			return EDNA3CookedContent::Everything;
		case static_cast<int32>(EDNA3CookedContent::Compiled):
			return EDNA3CookedContent::Compiled;
		default:
			return EDNA3CookedContent::Runtime;
		}
	}

	// The cook dependency function: the level CookedContentOf answers for the target whose ITargetPlatform::PlatformName
	// is Args' first string, of the CookedContent Args' rest holds as stored: its default, then a platform name and its
	// value for each platform it names. An incremental cook runs it again over the recorded Args, so a change of the
	// answer with the package unchanged (the rule, a platform's group) cooks it again; Args it cannot read and a target the
	// editor does not hold are errors, which cook it again. Game thread or a parallel game thread.
	static void HashCookedContent(FCbFieldViewIterator Args, UE::Cook::FCookDependencyContext& Context)
	{
		const FString PlatformName(Args.AsString());
		bool bRead = !Args.HasError();
		++Args;
		FPerPlatformDNA3CookedContent Stated;
		Stated.Default = Args.AsInt32();
		bRead = bRead && !Args.HasError();
		for (++Args; bRead && Args; ++Args)
		{
			const FName Platform(Args.AsString());
			bRead = !Args.HasError();
			++Args;
			Stated.PerPlatform.Add(Platform, Args.AsInt32());
			bRead = bRead && !Args.HasError();
		}
		const ITargetPlatform* Target = bRead ? GetTargetPlatformManagerRef().FindTargetPlatform(PlatformName) : nullptr;
		if (Target == nullptr)
		{
			Context.LogError(bRead ? FString::Printf(TEXT("%s is no target platform the editor holds"), *PlatformName) : FString(TEXT("the recorded arguments do not read")));
			return;
		}
		const uint8 Kept = static_cast<uint8>(CookedContentOf(Target, Stated));
		Context.Update(&Kept, sizeof(Kept));
	}

	UE_COOK_DEPENDENCY_FUNCTION(HashDNA3CookedContent, HashCookedContent);

	// What a cook of Asset for Target, never null, records of its level.
	static UE::Cook::FCookDependency CookedContentDependency(const UDNA3Asset& Asset, const ITargetPlatform* Target)
	{
		FCbWriter Arguments;
		Arguments.AddString(Target->PlatformName());
		Arguments.AddInteger(Asset.CookedContent.Default);
		for (const TPair<FName, int32>& Each : Asset.CookedContent.PerPlatform)
		{
			Arguments.AddString(Each.Key.ToString());
			Arguments.AddInteger(Each.Value);
		}
		return UE::Cook::FCookDependency::Function(UE_COOK_DEPENDENCY_FUNCTION_CALL(HashDNA3CookedContent), Arguments.Save());
	}
}

EDNA3CookedContent UDNA3Asset::CookedContentOf(const ITargetPlatform* Target) const
{
	return UE::DNA3Module::Private::CookedContentOf(Target, CookedContent);
}

TValueOrError<TSharedPtr<FDNA3ImageBulkData>, FString> UDNA3Asset::CreateCookedLayout(const ITargetPlatform* Target, const FString& CacheKey) const
{
	FDNA3Module& Module = FDNA3Module::Get();
	const IDNA3ImageExtension* ImageExtension = Module.GetImageExtension();
	const EDNA3CookedContent Kept = CookedContentOf(Target);
	// Under Compiled no source image is stored in place of a cooked one: each fall-back to it is the save's refusal.
	const bool bCompiled = Kept == EDNA3CookedContent::Compiled;
	if (ImageExtension == nullptr)
	{
		if (bCompiled)
		{
			return MakeError(FString(TEXT("its Cooked Content is Compiled units only and no image extension is registered")));
		}
		Module.LogCookWithoutImageExtension(GetPathName());
		return MakeValue(FDNA3ImageBulkData::Create(*Image, Kept));
	}
	// Under Compiled, the units the extension's compiled rig reads are asked of the cooked image itself; the filter ends
	// ahead of the locked image it reads.
	const auto LayoutOf = [this, ImageExtension, Target, Kept, bCompiled](const FDNA3Image& Cooked) -> TSharedPtr<FDNA3ImageBulkData>
	{
		if (!bCompiled)
		{
			return FDNA3ImageBulkData::Create(Cooked, Kept);
		}
		const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> Locked = Cooked.TryLock();
		const TUniquePtr<const n2io::ImageFilter> CompiledRigUnits = ImageExtension->MakeCompiledRigUnits(Locked, GetComposition(), Target);
		return FDNA3ImageBulkData::Create(Cooked, Kept, CompiledRigUnits.Get());
	};
	// A cooked image, the cache's or built here, is stored only behind the load gates, the structural gates, the hash
	// gate, the extension's check of its units and a stored layout made of it; else the refusal's words. The hash gate
	// refuses a cached image whose unit bytes changed after the Canonical save that hashed them.
	TSharedPtr<FDNA3ImageBulkData> Taken;
	const auto Gate = [this, &Module, ImageExtension, Target, &LayoutOf, &Taken](TArray<uint8>&& Bytes) -> FString
	{
		TValueOrError<TSharedRef<FDNA3Image>, dna3::Result> Loaded = FDNA3Image::Load(MoveTemp(Bytes), Module.GetMemoryResources());
		if (Loaded.HasError())
		{
			return FString::Printf(TEXT("it does not load: %hs"), dna3::statusName(Loaded.GetError().status));
		}
		const dna3::Result Gated = Loaded.GetValue()->TryLock()->GetDNA().validate(dna3::ValidationTier::Structural | dna3::ValidationTier::Hash);
		if (!Gated)
		{
			return FString::Printf(TEXT("it fails the structural gates or the hash gate: %hs"), dna3::statusName(Gated.status));
		}
		FString Refusal = ImageExtension->ValidateCookedImage(*Loaded.GetValue(), GetComposition(), Target);
		if (!Refusal.IsEmpty())
		{
			return Refusal;
		}
		Taken = LayoutOf(*Loaded.GetValue());
		return Taken.IsValid() ? FString() : FString(TEXT("it has no stored layout"));
	};
	FDNA3CookedImage CookedImage;
	const auto Build = [this, ImageExtension, Target, &CookedImage]() -> TArray<uint8>
	{
		CookedImage = ImageExtension->CookImage(*Image, GetComposition(), Target);
		return MoveTemp(CookedImage.Bytes);
	};
	using namespace UE::DNA3Module::Private;
	const FCookCacheResult Cooked = TakeOrBuildCooked(GetPathName(), TEXT("cooked image"), CacheKey, Gate, Build);
	switch (Cooked.Outcome)
	{
	case ECookCacheOutcome::Cached:
	case ECookCacheOutcome::Built:
		return MakeValue(MoveTemp(Taken));
	case ECookCacheOutcome::BuiltRefused:
		if (bCompiled)
		{
			return MakeError(FString::Printf(TEXT("its Cooked Content is Compiled units only and the cooked image is refused: %s"), *Cooked.Refusal));
		}
		UE_LOGF(LogDNA3, Warning, "%ls: no compiled unit is cooked: the cooked image is refused: %ls", *GetPathName(), *Cooked.Refusal);
		return MakeValue(FDNA3ImageBulkData::Create(*Image, Kept));
	case ECookCacheOutcome::NotBuilt:
		break;
	}
	switch (CookedImage.Status)
	{
	case EDNA3CookStatus::NothingToAdd:
		if (bCompiled)
		{
			return MakeError(FString(TEXT("its Cooked Content is Compiled units only and the image extension adds no compiled unit: the Representation Policy is Source")));
		}
		return MakeValue(FDNA3ImageBulkData::Create(*Image, Kept));
	case EDNA3CookStatus::ImageRefused:
		return MakeError(MoveTemp(CookedImage.Message));
	// Cooked with no bytes breaks the extension's contract: refused as no cook.
	case EDNA3CookStatus::Cooked:
	case EDNA3CookStatus::Refused:
		break;
	}
	if (bCompiled)
	{
		return MakeError(FString::Printf(TEXT("its Cooked Content is Compiled units only and no compiled unit is cooked: %s"), *CookedImage.Message));
	}
	UE_LOGF(LogDNA3, Warning, "%ls: no compiled unit is cooked: %ls", *GetPathName(), *CookedImage.Message);
	return MakeValue(FDNA3ImageBulkData::Create(*Image, Kept));
}

void UDNA3Asset::PostSaveRoot(FObjectPostSaveRootContext SaveContext)
{
	Super::PostSaveRoot(SaveContext);
	// A cook's entry stands: the cooker saves a package again for the same target with no PreSave (-DiffOnly,
	// -IncrementalValidate), and that pass writes what the first wrote.
	if (SaveContext.IsCooking())
	{
		return;
	}
	ForEachObjectWithPackage(GetPackage(), [](UObject* Object)
	{
		if (UDNA3Asset* Asset = Cast<UDNA3Asset>(Object))
		{
			Asset->SavedLayouts.Remove(nullptr);
		}
		return true;
	});
}

void UDNA3Asset::ClearAllCachedCookedPlatformData()
{
	Super::ClearAllCachedCookedPlatformData();
	SavedLayouts.Reset();
}

void UDNA3Asset::OnCookEvent(UE::Cook::ECookEvent CookEvent, UE::Cook::FCookEventContext& CookContext)
{
	Super::OnCookEvent(CookEvent, CookContext);
	// The extension is read on the game thread alone, and the cooker routes NeedsCook to the class default object on
	// task threads: the event is filtered ahead of the read.
	if (CookEvent != UE::Cook::ECookEvent::PlatformCookDependencies)
	{
		return;
	}
	// The level decides what the save writes, not what a load of the package reads.
	if (CookContext.IsCooking() && CookContext.GetTargetPlatform() != nullptr)
	{
		CookContext.AddSaveBuildDependency(UE::DNA3Module::Private::CookedContentDependency(*this, CookContext.GetTargetPlatform()));
	}
	if (const IDNA3ImageExtension* ImageExtension = FDNA3Module::Get().GetImageExtension())
	{
		ImageExtension->OnCookEvent(CookEvent, CookContext, EDNA3CookOutput::Image);
	}
}
#endif

void UDNA3Asset::PostLoad()
{
	Super::PostLoad();
	InitializeImage();
}

void UDNA3Asset::BeginDestroy()
{
	if (Image.IsValid())
	{
		Image->CancelFetch();
	}
	Super::BeginDestroy();
}

bool UDNA3Asset::IsReadyForFinishDestroy()
{
	return Super::IsReadyForFinishDestroy() && (!Image.IsValid() || !Image->HasFetchInFlight());
}

void UDNA3Asset::GetResourceSizeEx(FResourceSizeEx& CumulativeResourceSize)
{
	Super::GetResourceSizeEx(CumulativeResourceSize);
	// Off the game thread none of Image, BulkData or the image's resident size is read: the game thread replaces them.
	if (!IsInGameThread() || !Image.IsValid())
	{
		return;
	}
	if (!Image->IsStreamed())
	{
		CumulativeResourceSize.AddDedicatedSystemMemoryBytes(Image->GetBytes().Num());
		return;
	}
	CumulativeResourceSize.AddDedicatedSystemMemoryBytes(BulkData->GetInlineData().Num());
	// A residency's task fetches and unloads under the locked image it holds, so its units are read only where none stands.
	const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> Locked = Image->TryLock();
	if (!Locked.IsValid())
	{
		CumulativeResourceSize.AddDedicatedSystemMemoryBytes(static_cast<SIZE_T>(Image->GetResidentSize()));
		return;
	}
	for (const dna3::Fragment* Fragment : Locked->GetDNA().fragments())
	{
		CumulativeResourceSize.AddDedicatedSystemMemoryBytes(static_cast<SIZE_T>(Fragment->residentSize()));
	}
}

#if WITH_EDITOR
EDataValidationResult UDNA3Asset::IsDataValid(FDataValidationContext& Context) const
{
	EDataValidationResult Result = EDataValidationResult::Valid;
	if (!Image.IsValid())
	{
		Context.AddError(FText::Format(LOCTEXT("NoImage", "{0} holds no image: the log's error line on its load says why"), FText::FromString(GetPathName())));
		Result = EDataValidationResult::Invalid;
	}
	// The asset's own pair where its switch is on: the defaults', NAME_None, then every platform either value names. The
	// project's pair is the project's; a cook refuses a target whose resolved pair is reversed.
	TArray<FName> Platforms;
	if (bOverrideLODLimit)
	{
		MinLOD.PerPlatform.GetKeys(Platforms);
		for (const TPair<FName, int32>& Each : MaxLOD.PerPlatform)
		{
			Platforms.AddUnique(Each.Key);
		}
		Platforms.Insert(NAME_None, 0);
	}
	for (const FName Platform : Platforms)
	{
		const FDNA3AssetSettings Settings = SettingsOf(Platform);
		const int32 Min = Settings.MinLOD;
		const int32 Max = Settings.MaxLOD;
		if (Min > Max)
		{
			Context.AddError(FText::Format(LOCTEXT("MinLODCoarserThanMaxLOD", "{0}: its Minimum LOD for {1}, {2}, is coarser than its Maximum LOD, {3}"), FText::FromString(GetPathName()),
				Platform == NAME_None ? LOCTEXT("EveryPlatform", "every platform it names no value for") : FText::FromName(Platform), FText::AsNumber(Min), FText::AsNumber(Max)));
			Result = EDataValidationResult::Invalid;
		}
	}
	return CombineDataValidationResults(Super::IsDataValid(Context), Result);
}

TSharedPtr<ITransactionObjectAnnotation> UDNA3Asset::FactoryTransactionAnnotation(const ETransactionAnnotationCreationMode InCreationMode) const
{
	using namespace UE::DNA3Module::Private;

	if (InCreationMode == ETransactionAnnotationCreationMode::DefaultInstance)
	{
		return MakeShared<FImageAnnotation>();
	}
	return MakeShared<FImageAnnotation>(Image, BulkData);
}

void UDNA3Asset::PostEditUndo(TSharedPtr<ITransactionObjectAnnotation> TransactionAnnotation)
{
	using namespace UE::DNA3Module::Private;

	// The asset's annotations are FactoryTransactionAnnotation's alone.
	const FImageAnnotation* Recorded = static_cast<const FImageAnnotation*>(TransactionAnnotation.Get());
	if (Recorded != nullptr && Recorded->BulkData.IsValid())
	{
		BulkData = Recorded->BulkData.ToSharedRef();
		ReplaceImage(Recorded->Image);
	}
	// The transaction may have written the composition back with no annotation.
	NotifyImageReplaced();
	Super::PostEditUndo(TransactionAnnotation);
}
#endif

#if WITH_EDITORONLY_DATA
void UDNA3Asset::GetAssetRegistryTags(FAssetRegistryTagsContext Context) const
{
	Super::GetAssetRegistryTags(Context);
	if (AssetImportData != nullptr)
	{
		Context.AddTag(FAssetRegistryTag(SourceFileTagName(), AssetImportData->GetSourceData().ToJson(), FAssetRegistryTag::TT_Hidden));
		Context.AddTag(FAssetRegistryTag(UE::DNA3Module::ConvertedFromTagName, AssetImportData->ConvertedFrom.ToString(), FAssetRegistryTag::TT_Hidden));
		Context.AddTag(FAssetRegistryTag(UE::DNA3Module::DNA3ToolsRevisionTagName, AssetImportData->DNA3ToolsRevision, FAssetRegistryTag::TT_Hidden));
		AssetImportData->AppendAssetRegistryTags(Context);
	}
	if (!Image.IsValid())
	{
		return;
	}
	using namespace UE::DNA3Module::Private;

	// An asset of a cooked package has no import data, and a registry answer built from the loaded asset - a query of
	// loaded assets, a full update - drops a tag the asset does not add: its whole image says what the import data would.
	TOptional<FCapturedImage> Captured;
	if (const UDNA3AssetImportData* Recorded = AssetImportData.Get())
	{
		Captured = FCapturedImage{Recorded->DatabaseId, Recorded->AssetId, Recorded->DatabaseName, Recorded->AssetName, Recorded->NumLODs, Recorded->NumFragments};
	}
	else if (!Image->IsStreamed())
	{
		Captured = CaptureImage(Image->TryLock(), GetComposition());
	}
	if (Captured.IsSet())
	{
		Context.AddTag(FAssetRegistryTag(TEXT("DatabaseId"), FString::Printf(TEXT("%u"), Captured->DatabaseId), FAssetRegistryTag::TT_Numerical));
		Context.AddTag(FAssetRegistryTag(TEXT("DatabaseName"), Captured->DatabaseName, FAssetRegistryTag::TT_Alphabetical));
		Context.AddTag(FAssetRegistryTag(TEXT("AssetId"), FString::Printf(TEXT("%u"), Captured->AssetId), FAssetRegistryTag::TT_Numerical));
		Context.AddTag(FAssetRegistryTag(TEXT("AssetName"), Captured->AssetName, FAssetRegistryTag::TT_Alphabetical));
		Context.AddTag(FAssetRegistryTag(TEXT("NumLODs"), FString::Printf(TEXT("%u"), Captured->NumLODs), FAssetRegistryTag::TT_Numerical));
		Context.AddTag(FAssetRegistryTag(TEXT("NumFragments"), FString::Printf(TEXT("%u"), Captured->NumFragments), FAssetRegistryTag::TT_Numerical));
	}
	const int64 ImageSize = Image->IsStreamed() ? BulkData->GetImageSize() : static_cast<int64>(Image->GetBytes().Num());
	Context.AddTag(FAssetRegistryTag(TEXT("ImageSize"), FString::Printf(TEXT("%lld"), static_cast<long long>(ImageSize)), FAssetRegistryTag::TT_Numerical, FAssetRegistryTag::TD_Memory));
}

void UDNA3Asset::AppendToClassSchema(FAppendToClassSchemaContext& Context)
{
	Super::AppendToClassSchema(Context);
	Context.Update(DNA3LIB_N2IO_REVISION, sizeof(DNA3LIB_N2IO_REVISION) - 1);
	Context.Update(DNA3LIB_DNA3_REVISION, sizeof(DNA3LIB_DNA3_REVISION) - 1);
	const int32 Layout = FDNA3AssetCustomVersion::LatestVersion;
	Context.Update(&Layout, sizeof(Layout));
	const uint64 Declarations = UE::DNA3Module::WalkSchemaFingerprint();
	Context.Update(&Declarations, sizeof(Declarations));
}
#endif

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
void FDNA3AssetTestSeam::HandOut(UDNA3Asset& Asset, const TSharedRef<FDNA3Image>& Image)
{
	Asset.ReplaceImage(Image);
}

const FString& FDNA3AssetTestSeam::ValidateForCook(UDNA3Asset& Asset)
{
	Asset.ValidatedImage.Reset();
	Asset.ValidateForCook();
	return Asset.CookRefusal;
}

TSharedRef<const FDNA3ImageBulkData> FDNA3AssetTestSeam::GetBulkData(const UDNA3Asset& Asset)
{
	return Asset.BulkData;
}

TSharedPtr<const FDNA3ImageBulkData> FDNA3AssetTestSeam::GetSavedLayout(const UDNA3Asset& Asset)
{
	return Asset.SavedLayouts.FindRef(nullptr).Layout;
}

TSharedPtr<const FDNA3ImageBulkData> FDNA3AssetTestSeam::GetCookedLayout(const UDNA3Asset& Asset, const ITargetPlatform* Target)
{
	return Asset.SavedLayouts.FindRef(Target).Layout;
}

TArray<FString> FDNA3AssetTestSeam::GetCookKeyInputs(const UDNA3Asset& Asset, const ITargetPlatform* Target)
{
	return Asset.CookKeyInputs(Target);
}

FString FDNA3AssetTestSeam::GetCookKey(const TArray<FString>& Inputs)
{
	return UE::DNA3Module::Private::CookKeyOf(Inputs);
}

void FDNA3AssetTestSeam::HashCookedContentDependency(const UDNA3Asset& Asset, const ITargetPlatform* Target, UE::Cook::FCookDependencyContext& Context)
{
	const UE::Cook::FCookDependency Dependency = UE::DNA3Module::Private::CookedContentDependency(Asset, Target);
	UE::DNA3Module::Private::HashCookedContent(Dependency.GetFunctionArgs(), Context);
}

TOptional<TArray<uint8>> FDNA3AssetTestSeam::ReadWhole(const TSharedRef<const FDNA3ImageBulkData>& BulkData)
{
	UDNA3Asset* Reader = NewObject<UDNA3Asset>(GetTransientPackage());
	// The asset's member is non-const for its own loads; this reader only reads through it.
	Reader->BulkData = ConstCastSharedRef<FDNA3ImageBulkData>(BulkData);
	IConsoleVariable* Streams = IConsoleManager::Get().FindConsoleVariable(TEXT("a.RigLogic5.StreamInEditor"));
	const int32 Streamed = Streams->GetInt();
	Streams->Set(0, ECVF_SetByCode);
	Reader->InitializeImage();
	Streams->Set(Streamed, ECVF_SetByCode);
	TOptional<TArray<uint8>> Bytes;
	if (Reader->Image.IsValid())
	{
		Bytes.Emplace(Reader->Image->GetBytes());
	}
	Reader->MarkAsGarbage();
	return Bytes;
}

TSharedPtr<const FDNA3Image> FDNA3AssetTestSeam::LoadStreamed(const TSharedRef<const FDNA3ImageBulkData>& BulkData)
{
	UDNA3Asset* Reader = NewObject<UDNA3Asset>(GetTransientPackage());
	// The asset's member is non-const for its own loads; an editor's initialization releases nothing of it.
	Reader->BulkData = ConstCastSharedRef<FDNA3ImageBulkData>(BulkData);
	IConsoleVariable* Streams = IConsoleManager::Get().FindConsoleVariable(TEXT("a.RigLogic5.StreamInEditor"));
	const int32 Streamed = Streams->GetInt();
	Streams->Set(1, ECVF_SetByCode);
	Reader->InitializeImage();
	Streams->Set(Streamed, ECVF_SetByCode);
	const TSharedPtr<const FDNA3Image> Image = Reader->Image;
	Reader->MarkAsGarbage();
	return Image;
}

void FDNA3AssetTestSeam::HoldToFileLength(UDNA3Asset& Asset, int32 Payload, int64 Length)
{
	Asset.BulkData->FileLengths[Payload] = Length;
}
#endif

#undef LOCTEXT_NAMESPACE
