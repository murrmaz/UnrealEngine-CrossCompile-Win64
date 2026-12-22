// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "DNA3LegacyDNAConverter.h"

#include "DNA3Asset.h"
#include "DNA3AssetImportData.h"
#include "DNA3AssetUserData.h"
#include "DNA3ByteSource.h"
#include "DNA3CoordinateConvention.h"
#include "DNA3CoordinateSystem.h"
#include "DNA3Editor.h"
#include "DNA3Image.h"
#include "DNA3ImportOptions.h"
#include "DNA3ImportSteps.h"
#include "DNA3Module.h"
#include "DNA3VendoredRevisions.h"
#include "DNA.h"
#include "DNAAsset.h"
#include "DNAAssetUserData.h"
#include "DNACommon.h"
#include "DNAUtils.h"

#include "AssetImportTask.h"
#include "AssetRegistry/AssetData.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "Engine/SkeletalMesh.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformTime.h"
#include "Misc/Optional.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"
#include "SourceControlHelpers.h"
#include "Templates/Casts.h"
#include "UObject/Package.h"
#include "UObject/SavePackage.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"

#include <arrayview/ArrayView.h>
#include <dna3tools/Convert.h>
#include <pma/ScopedPtr.h>
#include <trio/streams/MemoryStream.h>

#include <cstddef>

#include UE_INLINE_GENERATED_CPP_BY_NAME(DNA3LegacyDNAConverter)

namespace UE::DNA3Editor::Private
{
	// EDirection's values are EDNA3AxisDirection's.
	static_assert(static_cast<int32>(EDirection::Left) == static_cast<int32>(EDNA3AxisDirection::Left));
	static_assert(static_cast<int32>(EDirection::Right) == static_cast<int32>(EDNA3AxisDirection::Right));
	static_assert(static_cast<int32>(EDirection::Up) == static_cast<int32>(EDNA3AxisDirection::Up));
	static_assert(static_cast<int32>(EDirection::Down) == static_cast<int32>(EDNA3AxisDirection::Down));
	static_assert(static_cast<int32>(EDirection::Front) == static_cast<int32>(EDNA3AxisDirection::Front));
	static_assert(static_cast<int32>(EDirection::Back) == static_cast<int32>(EDNA3AxisDirection::Back));

	// The legacy DNA a legacy object holds: its reader, the legacy asset whose configuration it is held under - none
	// for the RigLogic plugin's older asset user data, which has no configuration - and the object converted from:
	// that asset, else the mesh embedding the older user data.
	struct FLegacyDNA
	{
		TSharedPtr<IDNAReader> Reader;
		const UDNA* Asset = nullptr;
		UObject* ConvertedFrom = nullptr;
	};

	static FLegacyDNA LegacyDNAOf(UObject* LegacyObject)
	{
		UDNA* Legacy = Cast<UDNA>(LegacyObject);
		if (USkeletalMesh* Mesh = Cast<USkeletalMesh>(LegacyObject))
		{
			const UDNAAssetUserData* UserData = Mesh->GetAssetUserData<UDNAAssetUserData>();
			Legacy = UserData != nullptr ? UserData->DNAAsset.Get() : nullptr;
			if (Legacy == nullptr)
			{
				UDNAAsset* Older = Mesh->GetAssetUserData<UDNAAsset>();
				TSharedPtr<IDNAReader> Reader = Older != nullptr ? Older->GetDNAReader() : nullptr;
				return {Reader, nullptr, Reader.IsValid() ? Mesh : nullptr};
			}
		}
		TSharedPtr<IDNAReader> Reader = Legacy != nullptr ? Legacy->GetDNAReader() : nullptr;
		return {Reader, Legacy, Reader.IsValid() ? Legacy : nullptr};
	}

	FString FilenameOf(const FString& PackageName)
	{
		FString Filename;
		return FPackageName::TryConvertLongPackageNameToFilename(PackageName, Filename, FPackageName::GetAssetPackageExtension()) ? Filename : FString();
	}

	bool UsesSourceControl(bool bUseSourceControl)
	{
		return bUseSourceControl && USourceControlHelpers::IsEnabled() && USourceControlHelpers::IsAvailable();
	}

	// Empty where Filename can be written without a change made ahead: absent, writable, or open for check-out under
	// revision control; else why not. Asks the provider and changes nothing.
	FString UnwritableReason(const FString& Filename, bool bSourceControl)
	{
		IFileManager& Files = IFileManager::Get();
		if (!Files.FileExists(*Filename))
		{
			return FString();
		}
		if (bSourceControl)
		{
			const FSourceControlState State = USourceControlHelpers::QueryFileState(Filename, true);
			if (State.bIsCheckedOutOther)
			{
				return TEXT("is checked out by another user");
			}
			// A file open for add is no file to check out: it is written as it stands.
			if (State.bIsSourceControlled && !State.bIsCheckedOut && !State.bIsAdded && !State.bCanCheckOut)
			{
				return TEXT("cannot be checked out");
			}
			if (State.bIsSourceControlled)
			{
				return FString();
			}
		}
		return Files.IsReadOnly(*Filename) ? FString(TEXT("is read-only")) : FString();
	}

	// Filename checked out where revision control holds it and it is not checked out yet; then empty where it can be
	// written, else why not. Nothing is made writable by any other means.
	FString MakeWritable(const FString& Filename, bool bSourceControl)
	{
		IFileManager& Files = IFileManager::Get();
		if (!Files.FileExists(*Filename))
		{
			return FString();
		}
		if (bSourceControl)
		{
			const FSourceControlState State = USourceControlHelpers::QueryFileState(Filename, true);
			if (State.bIsSourceControlled && !State.bIsCheckedOut && !State.bIsAdded && !USourceControlHelpers::CheckOutFile(Filename, true))
			{
				return FString::Printf(TEXT("the check-out failed: %s"), *USourceControlHelpers::LastErrorMsg().ToString());
			}
		}
		return Files.IsReadOnly(*Filename) ? FString(TEXT("is read-only")) : FString();
	}

	// The meshes FDNA3LegacyPreflight::Meshes names, but for the one preflighted.
	TArray<USkeletalMesh*> MeshesNaming(UObject* ConvertedFrom)
	{
		TArray<USkeletalMesh*> Meshes;
		if (USkeletalMesh* Embedding = Cast<USkeletalMesh>(ConvertedFrom))
		{
			Meshes.Add(Embedding);
			return Meshes;
		}
		const UDNA* Legacy = Cast<UDNA>(ConvertedFrom);
		if (Legacy == nullptr)
		{
			return Meshes;
		}
		// The registry lists the packages that refer to the legacy asset's; only skeletal meshes among their assets load.
		IAssetRegistry& Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry")).Get();
		TArray<FName> Referencers;
		Registry.GetReferencers(Legacy->GetOutermost()->GetFName(), Referencers);
		for (const FName Referencer : Referencers)
		{
			TArray<FAssetData> Assets;
			Registry.GetAssetsByPackageName(Referencer, Assets);
			for (const FAssetData& Asset : Assets)
			{
				if (!Asset.IsInstanceOf(USkeletalMesh::StaticClass()))
				{
					continue;
				}
				USkeletalMesh* Mesh = Cast<USkeletalMesh>(Asset.GetAsset());
				const UDNAAssetUserData* UserData = Mesh != nullptr ? Mesh->GetAssetUserData<UDNAAssetUserData>() : nullptr;
				if (UserData != nullptr && UserData->DNAAsset.Get() == Legacy)
				{
					Meshes.AddUnique(Mesh);
				}
			}
		}
		return Meshes;
	}

	bool SavePackageTo(UPackage& Package, UObject* Asset, const FString& Filename)
	{
		IFileManager::Get().MakeDirectory(*FPaths::GetPath(Filename), true);
		FSavePackageArgs Arguments;
		Arguments.TopLevelFlags = RF_Public | RF_Standalone;
		return UPackage::SavePackage(&Package, Asset, *Filename, Arguments);
	}
}

FDNA3LegacyConversionConfig::FDNA3LegacyConversionConfig() :
	HalfRotationTolerance(dna3tools::kDefaultHalfRotationTolerance)
{
}

bool FDNA3LegacyDNAConverter::HasLegacyDNA(UObject* LegacyObject)
{
	return UE::DNA3Editor::Private::LegacyDNAOf(LegacyObject).Reader.IsValid();
}

TOptional<FDNA3CoordinateSystem> FDNA3LegacyDNAConverter::ConfiguredSystemOf(const FDNAConfig& Config)
{
	const auto IsAxis = [](EDirection Direction) { return static_cast<int32>(Direction) <= static_cast<int32>(EDirection::Back); };
	const auto IsSign = [](ERotationDirection Direction) { return Direction == ERotationDirection::Positive || Direction == ERotationDirection::Negative; };
	const FCoordinateSystem& Axes = Config.CoordinateSystem;
	const FRotationSign& Signs = Config.RotationSign;
	if (Config.CoordinateSystemTransformPolicy != ECoordinateSystemTransformPolicy::Transform ||
		!IsAxis(Axes.XAxis) || !IsAxis(Axes.YAxis) || !IsAxis(Axes.ZAxis) ||
		!IsSign(Signs.XAxis) || !IsSign(Signs.YAxis) || !IsSign(Signs.ZAxis) ||
		(Config.FaceWindingOrder != EFaceWindingOrder::CCW && Config.FaceWindingOrder != EFaceWindingOrder::CW))
	{
		return {};
	}
	const auto Axis = [](EDirection Direction) { return static_cast<EDNA3AxisDirection>(Direction); };
	const auto Sign = [](ERotationDirection Direction) { return Direction == ERotationDirection::Negative ? EDNA3RotationDirection::Negative : EDNA3RotationDirection::Positive; };
	FDNA3CoordinateSystem System;
	System.XAxis = Axis(Axes.XAxis);
	System.YAxis = Axis(Axes.YAxis);
	System.ZAxis = Axis(Axes.ZAxis);
	System.XRotation = Sign(Signs.XAxis);
	System.YRotation = Sign(Signs.YAxis);
	System.ZRotation = Sign(Signs.ZAxis);
	System.FaceWinding = Config.FaceWindingOrder == EFaceWindingOrder::CW ? EDNA3FaceWinding::Clockwise : EDNA3FaceWinding::CounterClockwise;
	return System;
}

FDNA3LegacyLODLimit UE::DNA3Converter::LODLimitOf(const FDNAConfig& Config)
{
	const auto Carried = [](const FPerPlatformInt& Legacy)
	{
		const auto Value = [](int32 Held) { return Held < 0 || Held > 255 ? 255 : Held; };
		FPerPlatformInt Limit(Value(Legacy.Default));
		for (const TPair<FName, int32>& Each : Legacy.PerPlatform)
		{
			Limit.PerPlatform.Add(Each.Key, Value(Each.Value));
		}
		return Limit;
	};
	return {Carried(Config.MaxLODPerPlatform), Carried(Config.MinLODPerPlatform)};
}

FString UE::DNA3Converter::DescribeCarried(const FDNA3LegacyLODLimit& Limit)
{
	const UDNA3Asset* Default = GetDefault<UDNA3Asset>();
	const auto Same = [](const FPerPlatformInt& A, const FPerPlatformInt& B) { return A.Default == B.Default && A.PerPlatform.OrderIndependentCompareEqual(B.PerPlatform); };
	if (Same(Limit.MinLOD, Default->MinLOD) && Same(Limit.MaxLOD, Default->MaxLOD))
	{
		return FString();
	}
	const auto Describe = [](const TCHAR* Label, const FPerPlatformInt& Value)
	{
		FString Text = FString::Printf(TEXT("%s %d"), Label, Value.Default);
		TArray<FName> Platforms;
		Value.PerPlatform.GetKeys(Platforms);
		Platforms.Sort(FNameLexicalLess());
		for (const FName Platform : Platforms)
		{
			Text += FString::Printf(TEXT(", %s %d"), *Platform.ToString(), Value.PerPlatform[Platform]);
		}
		return Text;
	};
	return Describe(TEXT("Minimum LOD"), Limit.MinLOD) + TEXT(", ") + Describe(TEXT("Maximum LOD"), Limit.MaxLOD);
}

void UE::DNA3Converter::LogConversionReport(FDNA3ImportSource& Source, const dna3tools::Report& Report, FFeedbackContext* Warn)
{
	using namespace UE::DNA3Editor::Private;
	using EType = dna3tools::Report::Type;

	TArray<EType> Types;
	for (std::size_t Index = 0; Index < Report.length(); ++Index)
	{
		const EType Type = Report.type(Index);
		const FString Line = FString::Printf(TEXT("%s: the legacy DNA conversion's %hs entry %hs: %hs"), *Source.Filename, dna3tools::toString(Type),
			dna3tools::codeName(Report.code(Index)), Report.where(Index).data());
		if (Type == EType::Content || Type == EType::Repair || Type == EType::Loss)
		{
			LogImportLine(Warn, ELogVerbosity::Warning, Line);
		}
		else
		{
			UE_LOGF(LogDNA3Editor, Verbose, "%ls", *Line);
		}
		Types.AddUnique(Type);
	}
	for (const EType Type : Types)
	{
		ListCounted(Source.Conversion, UTF8_TO_TCHAR(dna3tools::toString(Type)), static_cast<int32>(Report.numEntries(Type)));
	}
}

FDNA3ImportSource FDNA3LegacyDNAConverter::ConvertSource(const FString& Name, TConstArrayView<uint8> LegacyDNA, FFeedbackContext* Warn) const
{
	using namespace UE::DNA3Editor::Private;

	const double ReadStart = FPlatformTime::Seconds();
	FDNA3ImportSource Source;
	Source.Filename = Name;

	pma::MemoryResource* MemRes = FDNA3Module::Get().GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch);
	dna3tools::ImportConfig Config;
	Config.pruneDeltas = ConversionConfig.bPruneDeltas;
	Config.rewriteHalfRotationsAsTwists = true;
	Config.halfRotationTolerance = ConversionConfig.HalfRotationTolerance;
	dna3tools::Report Report{MemRes};
	const av::ConstArrayView<char> Legacy{reinterpret_cast<const char*>(LegacyDNA.GetData()), static_cast<std::size_t>(LegacyDNA.Num())};
	pma::ScopedPtr<trio::MemoryStream> Stream = pma::makeScoped<trio::MemoryStream>(MemRes);
	const bool bConverted = dna3tools::convertDNAToDNA3Stream(Legacy, Stream.get(), &Report, &Config, MemRes);
	UE::DNA3Converter::LogConversionReport(Source, Report, Warn);
	if (!bConverted)
	{
		Refuse(Source, ReadStart, FString::Printf(TEXT("%s: DNA3Tools refused the legacy DNA conversion"), *Name), Warn);
		return Source;
	}
	Source.DNA3ToolsRevision = TEXT(DNA3LIB_DNA3TOOLS_REVISION);
	TArray<uint8> ImageBytes = UE::DNA3Module::BytesOf(*Stream);
	if (ImageBytes.IsEmpty())
	{
		Refuse(Source, ReadStart, FString::Printf(TEXT("%s: the converted image is empty or past 2 GB"), *Name), Warn);
		return Source;
	}
	ImportAsRead(Source, MoveTemp(ImageBytes), ReadStart, Warn);
	return Source;
}

FDNA3LegacyPreflight FDNA3LegacyDNAConverter::Preflight(UObject* LegacyObject, FFeedbackContext* Warn) const
{
	using namespace UE::DNA3Editor::Private;

	FDNA3LegacyPreflight Found;
	const auto Refused = [&Found, Warn](const FString& Line, const UObject* Token)
	{
		Found.Refusal = Line;
		LogImportLine(Warn, ELogVerbosity::Error, Line, Token);
		return Found;
	};
	const FLegacyDNA Legacy = LegacyDNAOf(LegacyObject);
	if (Legacy.ConvertedFrom == nullptr)
	{
		return Refused(FString::Printf(TEXT("%s: holds no legacy DNA to convert"), *GetPathNameSafe(LegacyObject)), LegacyObject);
	}
	Found.ConvertedFrom = Legacy.ConvertedFrom;
	Found.Name = Legacy.ConvertedFrom->GetName() + TEXT("_DNA3");
	Found.PackageName = FPackageName::GetLongPackagePath(Legacy.ConvertedFrom->GetOutermost()->GetName()) / Found.Name;

	// The name is checked in the package that stands, in memory or on disk, which the check neither makes nor changes.
	UPackage* Standing = FindPackage(nullptr, *Found.PackageName);
	const bool bOnDisk = FPackageName::DoesPackageExist(Found.PackageName);
	if (!IsValid(Standing) && bOnDisk)
	{
		Standing = LoadPackage(nullptr, *Found.PackageName, LOAD_None);
	}
	UObject* There = IsValid(Standing) ? StaticFindObjectFast(UObject::StaticClass(), Standing, FName(*Found.Name), EFindObjectFlags::None, RF_NoFlags, EInternalObjectFlags::Garbage) : nullptr;
	// A file of the name that does not load, or holds no object of the name, would be saved over whole.
	if (bOnDisk && There == nullptr)
	{
		return Refused(FString::Printf(TEXT("%s: the package %s stands on disk and holds no object %s; nothing is converted over it"), *Legacy.ConvertedFrom->GetPathName(), *Found.PackageName, *Found.Name), Legacy.ConvertedFrom);
	}
	UDNA3Asset* Earlier = Cast<UDNA3Asset>(There);
	if (There != nullptr && (Earlier == nullptr || Earlier->AssetImportData == nullptr || Earlier->AssetImportData->ConvertedFrom != FSoftObjectPath(Legacy.ConvertedFrom)))
	{
		return Refused(FString::Printf(TEXT("%s: %s is no conversion of a legacy DNA of it; nothing is converted over it"), *Legacy.ConvertedFrom->GetPathName(), *There->GetPathName()), There);
	}
	Found.Earlier = Earlier;
	Found.Configured = Legacy.Asset != nullptr ? ConfiguredSystemOf(Legacy.Asset->DNAConfig) : TOptional<FDNA3CoordinateSystem>();

	TArray<uint8> LegacyBytes;
	SaveDNAToBuffer(Legacy.Reader.Get(), EDNADataLayer::All, LegacyBytes);
	Found.Source = ConvertSource(Legacy.ConvertedFrom->GetPathName(), LegacyBytes, Warn);
	Found.Source.ConvertedFrom = FSoftObjectPath(Legacy.ConvertedFrom);
	if (!Found.Source.Image.IsValid())
	{
		// ConvertSource logged it.
		Found.Refusal = Found.Source.Refusal;
		return Found;
	}

	const bool bSourceControl = UsesSourceControl(ConversionConfig.bUseSourceControl);
	TArray<const UPackage*, TInlineAllocator<4>> Changed;
	if (Earlier != nullptr)
	{
		Changed.Add(Earlier->GetOutermost());
	}
	if (ConversionConfig.bAttachEveryMesh || Legacy.Asset == nullptr)
	{
		Found.Meshes = MeshesNaming(Legacy.ConvertedFrom);
	}
	USkeletalMesh* Preflighted = Cast<USkeletalMesh>(LegacyObject);
	if (Preflighted != nullptr && Legacy.Asset != nullptr)
	{
		Found.Meshes.AddUnique(Preflighted);
	}
	for (const USkeletalMesh* Mesh : Found.Meshes)
	{
		Changed.AddUnique(Mesh->GetOutermost());
	}
	for (const UPackage* Package : Changed)
	{
		const FString Filename = FilenameOf(Package->GetName());
		const FString Reason = Filename.IsEmpty() ? FString(TEXT("names no file")) : UnwritableReason(Filename, bSourceControl);
		if (!Reason.IsEmpty())
		{
			return Refused(FString::Printf(TEXT("%s: %s %s; nothing is converted"), *Legacy.ConvertedFrom->GetPathName(), Filename.IsEmpty() ? *Package->GetName() : *Filename, *Reason), Legacy.ConvertedFrom);
		}
	}
	return Found;
}

FDNA3ImportResult FDNA3LegacyDNAConverter::Convert(const FDNA3LegacyPreflight& Checked, UDNA3AssetFactory& Factory, FFeedbackContext* Warn) const
{
	using namespace UE::DNA3Editor::Private;

	// A source DNA3Tools or the validation refused still reaches a dialog that shows the refusal; no other refusal does.
	const bool bSourceRefused = !Checked.Source.Refusal.IsEmpty() && Checked.Refusal == Checked.Source.Refusal;
	if (Checked.ConvertedFrom == nullptr || (!Checked.Refusal.IsEmpty() && !(bSourceRefused && Factory.IsInteractiveImport())))
	{
		return FDNA3ImportResult();
	}
	// Held through the dialog, under which the garbage collector may run.
	const TStrongObjectPtr<UDNA3ImportOptions> Options(NewObject<UDNA3ImportOptions>(GetTransientPackage()));
	if (Checked.Configured.IsSet())
	{
		Options->CoordinateSystem = *Checked.Configured;
	}
	else if (Checked.Source.Image.IsValid())
	{
		const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> Locked = Checked.Source.Image->TryLock();
		if (FragmentsOf(Locked->GetDNA()).Num() > 0)
		{
			Options->CoordinateSystem = SystemOf(*FragmentsOf(Locked->GetDNA())[0]);
		}
	}
	// The asset's package is made, or taken up again, only for an import that goes ahead; one this conversion
	// made is left as garbage where that import makes nothing.
	const UPackage* Beside = Checked.ConvertedFrom->GetOutermost();
	const bool bPackageStood = IsValid(FindPackage(nullptr, *Checked.PackageName));
	UPackage* Package = nullptr;
	const auto MakePackage = [&Package, Beside, &Checked]() -> UObject*
	{
		Package = PackageBeside(*Beside, Checked.Name);
		return Package;
	};
	const FDNA3ImportResult Imported = Factory.ImportInteractive(Checked.Source, *Options, UDNA3Asset::StaticClass(), MakePackage, FName(*Checked.Name), RF_Public | RF_Standalone | (Beside->GetFlags() & RF_Transient), nullptr, Warn);
	if (Imported.Asset == nullptr)
	{
		if (Package != nullptr && !bPackageStood)
		{
			Package->ClearFlags(RF_Public | RF_Standalone);
			Package->MarkAsGarbage();
		}
		return Imported;
	}
	if (!Checked.Configured.IsSet())
	{
		UE_LOGF(LogDNA3Editor, Log, "%ls: no legacy configuration names its coordinate system; the one its DNA declares was offered", *Checked.ConvertedFrom->GetPathName());
	}
	if (const UDNA* Legacy = Cast<UDNA>(Checked.ConvertedFrom))
	{
		const FDNA3LegacyLODLimit Limit = UE::DNA3Converter::LODLimitOf(Legacy->DNAConfig);
		const FString Carried = UE::DNA3Converter::DescribeCarried(Limit);
		Imported.Asset->Modify();
		Imported.Asset->MinLOD = Limit.MinLOD;
		Imported.Asset->MaxLOD = Limit.MaxLOD;
		// A limit at the class defaults is the legacy "every LOD": the project's limit applies to it as to a new asset.
		Imported.Asset->bOverrideLODLimit = !Carried.IsEmpty();
		if (!Carried.IsEmpty())
		{
			UE_LOGF(LogDNA3Editor, Log, "%ls: its legacy LOD limit carried: %ls", *Checked.ConvertedFrom->GetPathName(), *Carried);
		}
		if (!Legacy->DNAConfig.ExactLODs.IsEmpty())
		{
			LogImportLine(Warn, ELogVerbosity::Warning, FString::Printf(TEXT("%s: its legacy ExactLODs are not carried: a DNA3 asset holds a LOD limit, not a set of LODs"),
				*Checked.ConvertedFrom->GetPathName()), Checked.ConvertedFrom);
		}
	}
	if (Imported.bCreated && Imported.Asset->IsAsset())
	{
		FAssetRegistryModule::AssetCreated(Imported.Asset);
	}
	Imported.Asset->MarkPackageDirty();
	return Imported;
}

FDNA3ImportResult FDNA3LegacyDNAConverter::Convert(UObject* LegacyObject, UDNA3AssetFactory& Factory, FFeedbackContext* Warn) const
{
	return Convert(Preflight(LegacyObject, Warn), Factory, Warn);
}

bool FDNA3LegacyDNAConverter::Save(UDNA3Asset& Asset, FFeedbackContext* Warn) const
{
	using namespace UE::DNA3Editor::Private;

	UPackage* Package = Asset.GetOutermost();
	const FString Filename = FilenameOf(Package->GetName());
	if (Filename.IsEmpty())
	{
		LogImportLine(Warn, ELogVerbosity::Error, FString::Printf(TEXT("%s: %s names no file; it is not saved"), *Asset.GetPathName(), *Package->GetName()), &Asset);
		return false;
	}
	const bool bSourceControl = UsesSourceControl(ConversionConfig.bUseSourceControl);
	const bool bStands = IFileManager::Get().FileExists(*Filename);
	// A saved file the depot does not know is how a mesh would come to name an asset no one else receives.
	const bool bAdd = bSourceControl && (!bStands || !USourceControlHelpers::QueryFileState(Filename, true).bIsSourceControlled);
	// Convert dirties the package it imports into; a clean package's file is the asset as it stands.
	if (!bStands || Package->IsDirty())
	{
		const FString Reason = MakeWritable(Filename, bSourceControl);
		if (!Reason.IsEmpty())
		{
			LogImportLine(Warn, ELogVerbosity::Error, FString::Printf(TEXT("%s: %s %s; it is not saved"), *Asset.GetPathName(), *Filename, *Reason), &Asset);
			return false;
		}
		if (!SavePackageTo(*Package, &Asset, Filename))
		{
			LogImportLine(Warn, ELogVerbosity::Error, FString::Printf(TEXT("%s: the save to %s failed"), *Asset.GetPathName(), *Filename), &Asset);
			return false;
		}
	}
	if (bAdd && !USourceControlHelpers::MarkFileForAdd(Filename, true))
	{
		LogImportLine(Warn, ELogVerbosity::Error, FString::Printf(TEXT("%s: saved, but the mark for add of %s failed: %s"), *Asset.GetPathName(), *Filename, *USourceControlHelpers::LastErrorMsg().ToString()), &Asset);
		return false;
	}
	return true;
}

bool FDNA3LegacyDNAConverter::Attach(UDNA3Asset& Asset, USkeletalMesh& Mesh, FFeedbackContext* Warn) const
{
	using namespace UE::DNA3Editor::Private;

	// What the mesh carries, to put back where the save fails.
	UDNA3AssetUserData* Before = Mesh.GetAssetUserData<UDNA3AssetUserData>();
	UDNAAssetUserData* LegacyUserData = Mesh.GetAssetUserData<UDNAAssetUserData>();
	UDNAAsset* OlderUserData = Mesh.GetAssetUserData<UDNAAsset>();
	if (Before != nullptr && Before->DNA3Asset == &Asset && (ConversionConfig.bKeepLegacyUserData || (LegacyUserData == nullptr && OlderUserData == nullptr)))
	{
		return true;
	}
	UPackage* Package = Mesh.GetOutermost();
	const FString Filename = FilenameOf(Package->GetName());
	const FString Reason = Filename.IsEmpty() ? FString(TEXT("names no file")) : MakeWritable(Filename, UsesSourceControl(ConversionConfig.bUseSourceControl));
	if (!Reason.IsEmpty())
	{
		LogImportLine(Warn, ELogVerbosity::Error, FString::Printf(TEXT("%s: %s %s; %s is not attached"), *Mesh.GetPathName(), Filename.IsEmpty() ? *Package->GetName() : *Filename, *Reason, *Asset.GetPathName()), &Mesh);
		return false;
	}

	AttachUserData(Asset, Mesh);
	if (!ConversionConfig.bKeepLegacyUserData)
	{
		if (LegacyUserData != nullptr)
		{
			Mesh.RemoveUserDataOfClass(UDNAAssetUserData::StaticClass());
		}
		if (OlderUserData != nullptr)
		{
			Mesh.RemoveUserDataOfClass(UDNAAsset::StaticClass());
		}
	}
	if (SavePackageTo(*Package, &Mesh, Filename))
	{
		return true;
	}
	Mesh.RemoveUserDataOfClass(UDNA3AssetUserData::StaticClass());
	if (Before != nullptr)
	{
		Mesh.AddAssetUserData(Before);
	}
	if (!ConversionConfig.bKeepLegacyUserData && LegacyUserData != nullptr)
	{
		Mesh.AddAssetUserData(LegacyUserData);
	}
	if (!ConversionConfig.bKeepLegacyUserData && OlderUserData != nullptr)
	{
		Mesh.AddAssetUserData(OlderUserData);
	}
	LogImportLine(Warn, ELogVerbosity::Error, FString::Printf(TEXT("%s: the save to %s failed; its user data is as it was and %s is not attached"), *Mesh.GetPathName(), *Filename, *Asset.GetPathName()), &Mesh);
	return false;
}

FDNA3LegacyConversion FDNA3LegacyDNAConverter::ConvertAndAttach(const FDNA3LegacyPreflight& Checked, UDNA3AssetFactory& Factory, FFeedbackContext* Warn) const
{
	FDNA3LegacyConversion Conversion;
	Conversion.Imported = Convert(Checked, Factory, Warn);
	Conversion.bSaved = Conversion.Imported.Asset != nullptr && Save(*Conversion.Imported.Asset, Warn);
	for (int32 Index = 0; Conversion.bSaved && Index < Checked.Meshes.Num(); ++Index)
	{
		if (Attach(*Conversion.Imported.Asset, *Checked.Meshes[Index], Warn))
		{
			Conversion.Attached.Add(Checked.Meshes[Index]);
		}
	}
	return Conversion;
}

UDNA3AssetFactory* UE::DNA3Converter::MakeFactoryAskingNobody()
{
	UDNA3AssetFactory* Factory = NewObject<UDNA3AssetFactory>(GetTransientPackage());
	UAssetImportTask* Task = NewObject<UAssetImportTask>(Factory);
	Task->bAutomated = true;
	Factory->AssetImportTask = Task;
	return Factory;
}
