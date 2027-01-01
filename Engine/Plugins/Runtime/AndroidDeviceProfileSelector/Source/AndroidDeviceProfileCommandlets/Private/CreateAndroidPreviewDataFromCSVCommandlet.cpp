// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CreateAndroidPreviewDataFromCSVCommandlet.h"
#include "PIEPreviewDeviceSpecification.h"
#include "JsonObjectConverter.h"
#include "Dom/JsonObject.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/Csv/CsvParser.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(CreateAndroidPreviewDataFromCSVCommandlet)

DEFINE_LOG_CATEGORY_STATIC(LogCreateAndroidPreviewDataFromCSV, Log, All);

namespace
{
	// A parsed CSV row: array of null-terminated cell strings (owned by the FCsvParser).
	using FCsvRow = TArray<const TCHAR*>;

	// Config rules entries (used to refine hw, chipset and GPU names from known hardware info).
	struct FChipsetConfigRule
	{
		FString Hardware;
		FString Chipset;
		FString GPUFamily;
	};

	// One supported_devices.csv entry, keyed externally by ro.product.model.
	struct FDeviceNameEntry
	{
		FString RetailBranding;
		FString MarketingName;
	};

	// Telemetry CSV column names; every lookup routes through here so schema changes are a command-line fix (-Col*=).
	struct FTelemetryColumns
	{
		FString Platform = TEXT("platform");
		FString DeviceInfo = TEXT("cpu");
		FString GpuDriverVersion = TEXT("gpu_driver_ver_i");
		FString OSVersion = TEXT("os");
		FString GpuName = TEXT("gpu_adapter");
		FString ResX = TEXT("screen_resolution_w");
		FString ResY = TEXT("screen_resolution_h");
		FString NativeResX = TEXT("native_res_width");
		FString NativeResY = TEXT("native_res_height");
		FString MemoryMB = TEXT("installed_memory_mb");
		FString SafeZone = TEXT("safezone");
		FString CutoutDisplayW = TEXT("cutout_display_w");
		FString CutoutDisplayH = TEXT("cutout_display_h");
		FString Cutouts = TEXT("screen_insets");
		FString Corners = TEXT("screen_rounded_corners");
		FString DensityDPI = TEXT("screen_density_dpi");
	};

	FString GetCell(const FCsvRow& Row, const TMap<FString, int32>& HeaderMap, const FString& ColumnName)
	{
		if (const int32* ColIdx = HeaderMap.Find(ColumnName))
		{
			if (Row.IsValidIndex(*ColIdx) && Row[*ColIdx] != nullptr)
			{
				return FString(Row[*ColIdx]).TrimStartAndEnd();
			}
		}
		return FString();
	}

	TMap<FString, int32> BuildHeaderMap(const FCsvRow& HeaderRow)
	{
		TMap<FString, int32> HeaderMap;
		HeaderMap.Reserve(HeaderRow.Num());
		for (int32 Col = 0; Col < HeaderRow.Num(); ++Col)
		{
			HeaderMap.Add(FString(HeaderRow[Col]).TrimStartAndEnd(), Col);
		}
		return HeaderMap;
	}

	// Same chipset: line format the ADB commandlet consumes (Hardware, _, Chipset, GPUFamily, ...).
	TArray<FChipsetConfigRule> LoadConfigRules(const FString& ConfigRulesFile)
	{
		TArray<FChipsetConfigRule> HardwareToGPUName;
		if (ConfigRulesFile.IsEmpty())
		{
			UE_LOGF(LogCreateAndroidPreviewDataFromCSV, Display, "No -ConfigRules file specified; chipset/GPU refinement skipped.");
			return HardwareToGPUName;
		}

		TArray<FString> Results;
		if (!FFileHelper::LoadFileToStringArrayWithPredicate(Results, *ConfigRulesFile, [](const FString& Line) { return Line.StartsWith(TEXT("chipset:")); }))
		{
			UE_LOGF(LogCreateAndroidPreviewDataFromCSV, Warning, "Could not read config rules '%ls'; chipset/GPU refinement skipped.", *ConfigRulesFile);
			return HardwareToGPUName;
		}
		for (const FString& Line : Results)
		{
			FCsvParser LineParser(Line.RightChop(8));
			const FCsvParser::FRows& Rows = LineParser.GetRows();
			if (Rows.Num() == 1 && Rows[0].Num() == 7)
			{
				FChipsetConfigRule NewEntry;
				NewEntry.Hardware = FString(Rows[0][0]).TrimStartAndEnd().TrimQuotes();
				NewEntry.Chipset = FString(Rows[0][2]).TrimStartAndEnd().TrimQuotes();
				NewEntry.GPUFamily = FString(Rows[0][3]).TrimStartAndEnd().TrimQuotes();
				HardwareToGPUName.Add(NewEntry);
			}
		}
		return HardwareToGPUName;
	}

	void ApplyConfigRules(const TArray<FChipsetConfigRule>& HardwareToGPUName, FPIEAndroidDeviceProperties& AndroidProps)
	{
		// Empty Hardware would match every rule via Contains(""), so skip it.
		if (AndroidProps.Hardware.IsEmpty())
		{
			return;
		}
		for (const FChipsetConfigRule& ConfRule : HardwareToGPUName)
		{
			if (ConfRule.Hardware.Contains(AndroidProps.Hardware) || AndroidProps.Hardware.Contains(ConfRule.Hardware))
			{
				AndroidProps.Hardware = ConfRule.Hardware;
				AndroidProps.GPUFamily = ConfRule.GPUFamily;
				AndroidProps.Chipset = ConfRule.Chipset;
				// Keep going; later config rules take priority (matches the ADB commandlet).
			}
		}
	}

	// Loads the "supported devices" catalog CSV into a Model -> MarketingName map; on failure returns empty and file names fall back to raw model codes.
	TMap<FString, FDeviceNameEntry> LoadDeviceNameMap(const FString& CSVPath)
	{
		TMap<FString, FDeviceNameEntry> ModelToDevice;

		// The catalog ships as UTF-16; LoadFileToString detects the BOM and decodes it.
		FString CSVContents;
		if (!FFileHelper::LoadFileToString(CSVContents, *CSVPath))
		{
			UE_LOGF(LogCreateAndroidPreviewDataFromCSV, Warning, "Could not read marketing-names CSV '%ls'; file names will use raw model codes.", *CSVPath);
			return ModelToDevice;
		}

		const FCsvParser Parser(MoveTemp(CSVContents));
		const FCsvParser::FRows& Rows = Parser.GetRows();
		if (Rows.Num() < 2)
		{
			UE_LOGF(LogCreateAndroidPreviewDataFromCSV, Warning, "Marketing-names CSV '%ls' had no data rows.", *CSVPath);
			return ModelToDevice;
		}

		const TMap<FString, int32> HeaderMap = BuildHeaderMap(Rows[0]);
		if (HeaderMap.Find(TEXT("Model")) == nullptr || HeaderMap.Find(TEXT("Marketing Name")) == nullptr)
		{
			UE_LOGF(LogCreateAndroidPreviewDataFromCSV, Warning, "Marketing-names CSV is missing the 'Model'/'Marketing Name' columns.");
			return ModelToDevice;
		}

		ModelToDevice.Reserve(Rows.Num() - 1);
		for (int32 RowIndex = 1; RowIndex < Rows.Num(); ++RowIndex)
		{
			const FString Model = GetCell(Rows[RowIndex], HeaderMap, TEXT("Model"));
			const FString MarketingName = GetCell(Rows[RowIndex], HeaderMap, TEXT("Marketing Name"));
			if (!Model.IsEmpty() && !MarketingName.IsEmpty())
			{
				ModelToDevice.Add(Model, FDeviceNameEntry{ GetCell(Rows[RowIndex], HeaderMap, TEXT("Retail Branding")), MarketingName });
			}
		}

		UE_LOGF(LogCreateAndroidPreviewDataFromCSV, Log, "Loaded %d device-name mappings from '%ls'.", ModelToDevice.Num(), *CSVPath);
		return ModelToDevice;
	}

	// Known brands are matched first so "Samsung Xclipse 530" resolves to "Xclipse"; otherwise the leading alphabetic run ("Adreno (TM) 640" -> "Adreno").
	FString GetGPUBrand(const FString& GPUFamily)
	{
		static const TCHAR* KnownBrands[] = { TEXT("Xclipse"), TEXT("Mali"), TEXT("Adreno") };
		for (const TCHAR* Brand : KnownBrands)
		{
			if (GPUFamily.Contains(Brand))
			{
				return Brand;
			}
		}

		int32 NumChars = 0;
		while (NumChars < GPUFamily.Len() && FChar::IsAlpha(GPUFamily[NumChars]))
		{
			++NumChars;
		}
		return GPUFamily.Left(NumChars);
	}

	bool HasNonAsciiChars(const FString& Text)
	{
		for (const TCHAR Char : Text)
		{
			if (Char < 0x20 || Char > 0x7E)
			{
				return true;
			}
		}
		return false;
	}

	// User-facing file name: "{Make}{MarketingName} {GPUBrand} (OS{Version})"; devices not in the catalog fall back to the telemetry make and raw model code.
	FString BuildFriendlyDeviceName(const FPIEAndroidDeviceProperties& Android, const TMap<FString, FDeviceNameEntry>& ModelToDevice)
	{
		const FDeviceNameEntry* Entry = ModelToDevice.Find(Android.DeviceModel);
		FString Make = (Entry != nullptr && !Entry->RetailBranding.IsEmpty()) ? Entry->RetailBranding : Android.DeviceMake;
		FString DisplayModel = (Entry != nullptr) ? Entry->MarketingName : Android.DeviceModel;

		// Localized names fall back to the telemetry values so file names stay ASCII.
		if (HasNonAsciiChars(Make))
		{
			Make = Android.DeviceMake;
		}
		if (HasNonAsciiChars(DisplayModel))
		{
			DisplayModel = Android.DeviceModel;
		}

		// Some marketing names already include the brand ("OnePlus 7 Pro"); strip it so the make isn't doubled.
		if (!Make.IsEmpty() && DisplayModel.StartsWith(Make))
		{
			DisplayModel = DisplayModel.RightChop(Make.Len()).TrimStart();
		}

		DisplayModel.ReplaceInline(TEXT(" "), TEXT(""));
		FString FriendlyName = (Make.IsEmpty() || DisplayModel.IsEmpty()) ? (Make + DisplayModel) : (Make + TEXT(" ") + DisplayModel);

		const FString GPUBrand = GetGPUBrand(Android.GPUFamily);
		if (!GPUBrand.IsEmpty())
		{
			FriendlyName += TEXT(" ") + GPUBrand;
		}
		FriendlyName += FString::Printf(TEXT(" (OS%s)"), *Android.AndroidVersion);
		return FriendlyName;
	}

	// Parses a telemetry JSON-array cell (e.g. screen_insets, screen_rounded_corners) into its element objects.
	TArray<TSharedPtr<FJsonValue>> ParseJsonArrayCell(const FString& CellJson)
	{
		TArray<TSharedPtr<FJsonValue>> Elements;
		if (CellJson.IsEmpty())
		{
			return Elements;
		}
		TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(CellJson);
		FJsonSerializer::Deserialize(Reader, Elements);
		return Elements;
	}

	// Builds a device spec from one telemetry row; returns false for rows to skip (non-Android, missing make/model, below GLES3).
	bool BuildDeviceSpecFromRow(const FCsvRow& Row, const TMap<FString, int32>& HeaderMap, const FTelemetryColumns& Columns, FPIEPreviewDeviceSpecifications& OutSpecs, FString& OutDeviceName)
	{
		if (!GetCell(Row, HeaderMap, Columns.Platform).Equals(TEXT("Android"), ESearchCase::IgnoreCase))
		{
			return false;
		}

		// The device-info field is "Make|Model|SoC" (the SoC token can itself contain commas).
		TArray<FString> CpuTokens;
		GetCell(Row, HeaderMap, Columns.DeviceInfo).ParseIntoArray(CpuTokens, TEXT("|"), false);
		const FString Make = CpuTokens.IsValidIndex(0) ? CpuTokens[0].TrimStartAndEnd() : FString();
		const FString Model = CpuTokens.IsValidIndex(1) ? CpuTokens[1].TrimStartAndEnd() : FString();
		const FString Hardware = CpuTokens.IsValidIndex(2) ? CpuTokens[2].TrimStartAndEnd() : FString();
		if (Make.IsEmpty() || Model.IsEmpty())
		{
			return false;
		}

		// gpu_driver_ver_i is "[VulkanVer|]GLVersion"; no pipe means GL-only.
		FString VulkanVersion;
		FString GLVersion;
		if (!GetCell(Row, HeaderMap, Columns.GpuDriverVersion).Split(TEXT("|"), &VulkanVersion, &GLVersion))
		{
			GLVersion = GetCell(Row, HeaderMap, Columns.GpuDriverVersion);
			VulkanVersion.Empty();
		}
		VulkanVersion.TrimStartAndEndInline();
		GLVersion.TrimStartAndEndInline();

		// OpenGL ES 2.0 devices are no longer supported (mirrors ExportPreviewDevice's gate).
		if (!GLVersion.Contains(TEXT("OpenGL ES 3")))
		{
			return false;
		}

		// The OS field is e.g. "Android 15"; HumanAndroidVersion is just the number.
		FString AndroidVersion = GetCell(Row, HeaderMap, Columns.OSVersion);
		AndroidVersion.RemoveFromStart(TEXT("Android "), ESearchCase::IgnoreCase);
		AndroidVersion.TrimStartAndEndInline();

		// Strip the telemetry's RHI suffix to match the renderer string a real device reports.
		FString GPUFamily = GetCell(Row, HeaderMap, Columns.GpuName);
		GPUFamily.RemoveFromEnd(TEXT(" Vulkan"));
		GPUFamily.RemoveFromEnd(TEXT(" OpenGL"));
		GPUFamily.TrimStartAndEndInline();

		int32 ResolutionX = FCString::Atoi(*GetCell(Row, HeaderMap, Columns.ResX));
		int32 ResolutionY = FCString::Atoi(*GetCell(Row, HeaderMap, Columns.ResY));
		if (ResolutionX <= 0 || ResolutionY <= 0)
		{
			ResolutionX = FCString::Atoi(*GetCell(Row, HeaderMap, Columns.NativeResX));
			ResolutionY = FCString::Atoi(*GetCell(Row, HeaderMap, Columns.NativeResY));
		}
		if (ResolutionX <= 0 || ResolutionY <= 0)
		{
			return false;
		}

		// Round to nearest GB with Android's 384MB margin, same as ExportPreviewDevice.
		const uint64 TotalPhysicalKB = (uint64)FCString::Atoi64(*GetCell(Row, HeaderMap, Columns.MemoryMB)) * 1024;
		const uint64 TotalPhysicalGB = (TotalPhysicalKB + 384 * 1024 - 1) / 1024 / 1024;

		// safezone is fractional (0..1) per edge; insets stay fractional in the JSON, matching the ADB path.
		float InsetLeft = 0.0f, InsetTop = 0.0f, InsetRight = 0.0f, InsetBottom = 0.0f;
		const FString SafezoneJson = GetCell(Row, HeaderMap, Columns.SafeZone);
		if (!SafezoneJson.IsEmpty())
		{
			TSharedPtr<FJsonObject> SafezoneObj;
			TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(SafezoneJson);
			if (FJsonSerializer::Deserialize(Reader, SafezoneObj) && SafezoneObj.IsValid())
			{
				SafezoneObj->TryGetNumberField(TEXT("l"), InsetLeft);
				SafezoneObj->TryGetNumberField(TEXT("t"), InsetTop);
				SafezoneObj->TryGetNumberField(TEXT("r"), InsetRight);
				SafezoneObj->TryGetNumberField(TEXT("b"), InsetBottom);
			}
		}

		int32 GeometryWidth = FCString::Atoi(*GetCell(Row, HeaderMap, Columns.CutoutDisplayW));
		int32 GeometryHeight = FCString::Atoi(*GetCell(Row, HeaderMap, Columns.CutoutDisplayH));
		if (GeometryWidth <= 0 || GeometryHeight <= 0)
		{
			GeometryWidth = ResolutionX;
			GeometryHeight = ResolutionY;
		}

		TArray<FPIEPreviewDeviceCutout> Cutouts;
		for (const TSharedPtr<FJsonValue>& Value : ParseJsonArrayCell(GetCell(Row, HeaderMap, Columns.Cutouts)))
		{
			const TSharedPtr<FJsonObject>* Obj = nullptr;
			if (Value.IsValid() && Value->TryGetObject(Obj) && Obj != nullptr && (*Obj).IsValid())
			{
				FPIEPreviewDeviceCutout Cutout;
				(*Obj)->TryGetNumberField(TEXT("l"), Cutout.Left);
				(*Obj)->TryGetNumberField(TEXT("t"), Cutout.Top);
				(*Obj)->TryGetNumberField(TEXT("r"), Cutout.Right);
				(*Obj)->TryGetNumberField(TEXT("b"), Cutout.Bottom);
				// Zero-area rects are unused-edge placeholders (mirrors the ADB capture) and would corrupt the rotation decision below.
				if (Cutout.Right - Cutout.Left > 0.0f && Cutout.Bottom - Cutout.Top > 0.0f)
				{
					Cutouts.Add(Cutout);
				}
			}
		}

		TArray<FPIEPreviewDeviceRoundedCorner> RoundedCorners;
		for (const TSharedPtr<FJsonValue>& Value : ParseJsonArrayCell(GetCell(Row, HeaderMap, Columns.Corners)))
		{
			const TSharedPtr<FJsonObject>* Obj = nullptr;
			if (Value.IsValid() && Value->TryGetObject(Obj) && Obj != nullptr && (*Obj).IsValid())
			{
				FPIEPreviewDeviceRoundedCorner Corner;
				(*Obj)->TryGetNumberField(TEXT("pos"), Corner.Position);
				(*Obj)->TryGetNumberField(TEXT("r"), Corner.Radius);
				(*Obj)->TryGetNumberField(TEXT("cx"), Corner.CenterX);
				(*Obj)->TryGetNumberField(TEXT("cy"), Corner.CenterY);
				// Positions outside 0..3 or non-positive radii are telemetry garbage (mirrors the ADB capture).
				if (Corner.Position >= 0 && Corner.Position <= 3 && Corner.Radius > 0.0f)
				{
					RoundedCorners.Add(Corner);
				}
			}
		}

		// Rows are captured in whichever direction the device was held; rotate 180deg so the camera sits top in portrait / left in landscape.
		{
			const bool bRecordedLandscape = GeometryWidth > GeometryHeight;
			const float LongAxisLen = bRecordedLandscape ? (float)GeometryWidth : (float)GeometryHeight;
			float CameraCenter = 0.0f;
			if (Cutouts.Num() > 0)
			{
				CameraCenter = bRecordedLandscape ? (Cutouts[0].Left + Cutouts[0].Right) * 0.5f : (Cutouts[0].Top + Cutouts[0].Bottom) * 0.5f;
			}
			else
			{
				const float NearInset = bRecordedLandscape ? InsetLeft : InsetTop;
				const float FarInset = bRecordedLandscape ? InsetRight : InsetBottom;
				CameraCenter = FarInset > NearInset ? LongAxisLen : 0.0f;
			}
			if (CameraCenter > LongAxisLen * 0.5f)
			{
				Swap(InsetLeft, InsetRight);
				Swap(InsetTop, InsetBottom);
				for (FPIEPreviewDeviceCutout& Cutout : Cutouts)
				{
					const float OldLeft = Cutout.Left;
					const float OldTop = Cutout.Top;
					Cutout.Left = (float)GeometryWidth - Cutout.Right;
					Cutout.Right = (float)GeometryWidth - OldLeft;
					Cutout.Top = (float)GeometryHeight - Cutout.Bottom;
					Cutout.Bottom = (float)GeometryHeight - OldTop;
				}
				for (FPIEPreviewDeviceRoundedCorner& Corner : RoundedCorners)
				{
					Corner.Position = (Corner.Position + 2) % 4;
					Corner.CenterX = (float)GeometryWidth - Corner.CenterX;
					Corner.CenterY = (float)GeometryHeight - Corner.CenterY;
				}
			}
		}

		PIEPreviewDeviceGeometry::NormalizeCutoutRects(Cutouts, (float)GeometryWidth, (float)GeometryHeight);

		// Corner/cutout coordinates are captured in cutout_display space; emit them in resolution space.
		if (GeometryWidth != ResolutionX || GeometryHeight != ResolutionY)
		{
			const float ScaleX = (float)ResolutionX / (float)GeometryWidth;
			const float ScaleY = (float)ResolutionY / (float)GeometryHeight;
			for (FPIEPreviewDeviceCutout& Cutout : Cutouts)
			{
				Cutout.Left *= ScaleX;
				Cutout.Right *= ScaleX;
				Cutout.Top *= ScaleY;
				Cutout.Bottom *= ScaleY;
			}
			for (FPIEPreviewDeviceRoundedCorner& Corner : RoundedCorners)
			{
				Corner.CenterX *= ScaleX;
				Corner.CenterY *= ScaleY;
				Corner.Radius *= 0.5f * (ScaleX + ScaleY);
			}
		}

		OutSpecs = FPIEPreviewDeviceSpecifications();
		OutSpecs.DevicePlatform = EPIEPreviewDeviceType::Android;
		OutSpecs.ResolutionX = ResolutionX;
		OutSpecs.ResolutionY = ResolutionY;
		OutSpecs.ResolutionYImmersiveMode = 0;
		OutSpecs.InsetsLeft = InsetLeft;
		OutSpecs.InsetsTop = InsetTop;
		OutSpecs.InsetsRight = InsetRight;
		OutSpecs.InsetsBottom = InsetBottom;
		OutSpecs.PPI = FCString::Atoi(*GetCell(Row, HeaderMap, Columns.DensityDPI));
		OutSpecs.ScaleFactors = { 0.25f, 0.5f, 0.75f, 1.0f };
		OutSpecs.RoundedCorners = MoveTemp(RoundedCorners);
		OutSpecs.Cutouts = MoveTemp(Cutouts);

		FPIEAndroidDeviceProperties& Android = OutSpecs.AndroidProperties;
		Android.Version = ANDROID_DEVICE_PROPERTIES_VERSION;
		Android.AndroidVersion = AndroidVersion;
		Android.DeviceModel = Model;
		Android.DeviceMake = Make;
		Android.GLVersion = GLVersion;
		Android.GPUFamily = GPUFamily;
		Android.VulkanVersion = VulkanVersion;
		Android.Hardware = Hardware;
		Android.TotalPhysicalGB = FString::Printf(TEXT("%" UINT64_FMT), TotalPhysicalGB);
		Android.UsingHoudini = false;
		Android.VulkanAvailable = !(VulkanVersion.IsEmpty() || VulkanVersion.Contains(TEXT("0.0.0")));

		OutDeviceName = FString::Printf(TEXT("%s_%s(OS%s)"), *Make, *Model, *AndroidVersion);
		return true;
	}

	bool SerializeAndSave(const FPIEPreviewDeviceSpecifications& DeviceSpecs, const FString& OutPath)
	{
		TSharedPtr<FJsonObject> JsonObject = FJsonObjectConverter::UStructToJsonObject<FPIEPreviewDeviceSpecifications>(DeviceSpecs);
		if (!JsonObject.IsValid())
		{
			return false;
		}

		// Strip the platform fields that don't apply to Android (matches ExportPreviewDevice).
		JsonObject->RemoveField(TEXT("IOSProperties"));
		JsonObject->RemoveField(TEXT("switchProperties"));
		// The deprecated bezel block is never populated; do not emit it.
		JsonObject->RemoveField(TEXT("bezelProperties"));

		FString OutputString;
		TSharedRef<TJsonWriter<>> Writer = TJsonWriterFactory<>::Create(&OutputString);
		FJsonSerializer::Serialize(JsonObject.ToSharedRef(), Writer);

		return FFileHelper::SaveStringToFile(OutputString, *OutPath);
	}
}

UCreateAndroidPreviewDataFromCSVCommandlet::UCreateAndroidPreviewDataFromCSVCommandlet()
{
	IsClient = false;
	IsServer = false;
	// Keep editor-mode init: IsEditor=false boots the game path, whose asset manager may preload game content (e.g. Fortnite).
	IsEditor = true;
	LogToConsole = true;
}

int32 UCreateAndroidPreviewDataFromCSVCommandlet::Main(const FString& RawCommandLine)
{
	TArray<FString> Tokens;
	TArray<FString> Switches;
	TMap<FString, FString> Params;
	ParseCommandLine(*RawCommandLine, Tokens, Switches, Params);

	const FString CSVList = Params.FindRef(TEXT("CSV"));
	FString OutputFolder = Params.FindRef(TEXT("OutputFolder"));
	FString ConfigRulesFile = Params.FindRef(TEXT("ConfigRules"));
	FString MarketingNamesCSV = Params.FindRef(TEXT("MarketingNamesCSV"));
	OutputFolder.TrimQuotesInline();
	OutputFolder.TrimStartAndEndInline();
	ConfigRulesFile.TrimQuotesInline();
	ConfigRulesFile.TrimStartAndEndInline();
	MarketingNamesCSV.TrimQuotesInline();
	MarketingNamesCSV.TrimStartAndEndInline();

	// Optional -Col*= overrides remap the telemetry columns when the export schema changes.
	FTelemetryColumns Columns;
	auto OverrideColumn = [&Params](const TCHAR* ParamName, FString& InOutColumn)
	{
		if (const FString* Value = Params.Find(ParamName))
		{
			InOutColumn = Value->TrimQuotes().TrimStartAndEnd();
		}
	};
	OverrideColumn(TEXT("ColPlatform"), Columns.Platform);
	OverrideColumn(TEXT("ColDeviceInfo"), Columns.DeviceInfo);
	OverrideColumn(TEXT("ColGpuDriverVersion"), Columns.GpuDriverVersion);
	OverrideColumn(TEXT("ColOSVersion"), Columns.OSVersion);
	OverrideColumn(TEXT("ColGpuName"), Columns.GpuName);
	OverrideColumn(TEXT("ColResX"), Columns.ResX);
	OverrideColumn(TEXT("ColResY"), Columns.ResY);
	OverrideColumn(TEXT("ColNativeResX"), Columns.NativeResX);
	OverrideColumn(TEXT("ColNativeResY"), Columns.NativeResY);
	OverrideColumn(TEXT("ColMemoryMB"), Columns.MemoryMB);
	OverrideColumn(TEXT("ColSafeZone"), Columns.SafeZone);
	OverrideColumn(TEXT("ColCutoutDisplayW"), Columns.CutoutDisplayW);
	OverrideColumn(TEXT("ColCutoutDisplayH"), Columns.CutoutDisplayH);
	OverrideColumn(TEXT("ColCutouts"), Columns.Cutouts);
	OverrideColumn(TEXT("ColCorners"), Columns.Corners);
	OverrideColumn(TEXT("ColDensityDPI"), Columns.DensityDPI);

	if (CSVList.IsEmpty())
	{
		UE_LOGF(LogCreateAndroidPreviewDataFromCSV, Error, "Missing required -CSV=\"file1.csv;file2.csv\" argument.");
		return 1;
	}
	if (OutputFolder.IsEmpty())
	{
		UE_LOGF(LogCreateAndroidPreviewDataFromCSV, Error, "Missing required -OutputFolder= argument.");
		return 1;
	}

	IFileManager::Get().MakeDirectory(*OutputFolder, true);
	if (!IFileManager::Get().DirectoryExists(*OutputFolder))
	{
		UE_LOGF(LogCreateAndroidPreviewDataFromCSV, Error, "Could not create output folder '%ls'.", *OutputFolder);
		return 1;
	}

	const TArray<FChipsetConfigRule> HardwareToGPUName = LoadConfigRules(ConfigRulesFile);
	const TMap<FString, FDeviceNameEntry> ModelToDevice = MarketingNamesCSV.IsEmpty() ? TMap<FString, FDeviceNameEntry>() : LoadDeviceNameMap(MarketingNamesCSV);

	TArray<FString> CSVPaths;
	CSVList.ParseIntoArray(CSVPaths, TEXT(";"), true);

	TSet<FString> AlreadyExported;
	struct FBestDevice
	{
		FPIEPreviewDeviceSpecifications Specs;
		uint64 Score = 0;
	};
	TMap<FString, FBestDevice> BestByFileName;
	int32 NumDuplicate = 0;
	int32 NumSkipped = 0;

	for (FString CSVPath : CSVPaths)
	{
		CSVPath.TrimQuotesInline();
		CSVPath.TrimStartAndEndInline();
		if (CSVPath.IsEmpty())
		{
			continue;
		}

		FString CSVContents;
		if (!FFileHelper::LoadFileToString(CSVContents, *CSVPath))
		{
			UE_LOGF(LogCreateAndroidPreviewDataFromCSV, Error, "Failed to load CSV '%ls'.", *CSVPath);
			continue;
		}

		const FCsvParser Parser(MoveTemp(CSVContents));
		const FCsvParser::FRows& Rows = Parser.GetRows();
		if (Rows.Num() < 2)
		{
			UE_LOGF(LogCreateAndroidPreviewDataFromCSV, Warning, "CSV '%ls' has no data rows.", *CSVPath);
			continue;
		}

		const TMap<FString, int32> HeaderMap = BuildHeaderMap(Rows[0]);
		UE_LOGF(LogCreateAndroidPreviewDataFromCSV, Log, "Processing '%ls' (%d data rows).", *CSVPath, Rows.Num() - 1);

		for (int32 RowIndex = 1; RowIndex < Rows.Num(); ++RowIndex)
		{
			FPIEPreviewDeviceSpecifications DeviceSpecs;
			FString DeviceName;
			if (!BuildDeviceSpecFromRow(Rows[RowIndex], HeaderMap, Columns, DeviceSpecs, DeviceName))
			{
				++NumSkipped;
				continue;
			}

			ApplyConfigRules(HardwareToGPUName, DeviceSpecs.AndroidProperties);
			const FString FriendlyName = FPaths::MakeValidFileName(BuildFriendlyDeviceName(DeviceSpecs.AndroidProperties, ModelToDevice));

			// One file per unique device; first occurrence wins (pass Vulkan CSV first).
			if (AlreadyExported.Contains(DeviceName))
			{
				++NumDuplicate;
				continue;
			}
			AlreadyExported.Add(DeviceName);

			// Regional model variants share one marketing name; keep the best row (most corners, then largest resolution).
			const uint64 Score = ((uint64)DeviceSpecs.RoundedCorners.Num() << 32) | ((uint64)DeviceSpecs.ResolutionX * (uint64)DeviceSpecs.ResolutionY);
			FBestDevice* Existing = BestByFileName.Find(FriendlyName);
			if (Existing == nullptr)
			{
				FBestDevice& Best = BestByFileName.Add(FriendlyName);
				Best.Specs = MoveTemp(DeviceSpecs);
				Best.Score = Score;
			}
			else if (Score > Existing->Score)
			{
				Existing->Specs = MoveTemp(DeviceSpecs);
				Existing->Score = Score;
			}
		}
	}

	const int32 NumVariantsFolded = AlreadyExported.Num() - BestByFileName.Num();
	int32 NumWritten = 0;
	for (const TPair<FString, FBestDevice>& Pair : BestByFileName)
	{
		const FString ExportPath = OutputFolder / (Pair.Key + TEXT(".json"));
		if (SerializeAndSave(Pair.Value.Specs, ExportPath))
		{
			++NumWritten;
			UE_LOGF(LogCreateAndroidPreviewDataFromCSV, Verbose, "Wrote '%ls'.", *ExportPath);
		}
		else
		{
			UE_LOGF(LogCreateAndroidPreviewDataFromCSV, Warning, "Failed to write '%ls'.", *ExportPath);
		}
	}

	UE_LOGF(LogCreateAndroidPreviewDataFromCSV, Display, "Done. Devices written: %d, model variants folded: %d, duplicate rows skipped: %d, non-Android/invalid rows skipped: %d.", NumWritten, NumVariantsFolded, NumDuplicate, NumSkipped);
	return 0;
}
