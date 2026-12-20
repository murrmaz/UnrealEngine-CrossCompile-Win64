// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "AIAssistantHostServices.h"

#include "AssetRegistry/AssetRegistryModule.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "AssetToolsModule.h"
#include "Containers/Ticker.h"
#include "ContentBrowserDataSubsystem.h"
#include "Editor.h"
#include "Dom/JsonObject.h"
#include "Engine/World.h"
#include "EngineAnalytics.h"
#include "GeneralProjectSettings.h"
#include "HAL/FileManager.h"
#include "IAnalyticsProviderET.h"
#include "IAssetTools.h"
#include "IContentBrowserDataModule.h"
#include "ImageCore.h"
#include "ImageUtils.h"
#include "IModelContextProtocolModule.h"
#include "Materials/Material.h"
#include "Misc/App.h"
#include "Misc/AutomationTest.h"
#include "Misc/Base64.h"
#include "Misc/FileHelper.h"
#include "Misc/Guid.h"
#include "Misc/NamePermissionList.h"
#include "Misc/ObjectThumbnail.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "ModelContextProtocolServer.h"
#include "ModelContextProtocolSettings.h"
#include "ObjectTools.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "UObject/Package.h"
#include "UObject/SoftObjectPath.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectHash.h"

#include "AIAssistantAgentUndoStagingBackend.h"
#include "AIAssistantStagingBackend.h"
#include "AIAssistantTestFlags.h"
#include "AIAssistantTestObject.h"
#include "ToolsetRegistry/AgentUndoRecorder.h"
#include "ToolsetRegistry/AgentUndoSubsystem.h"
#include "ToolsetRegistry/DelegateHandle.h"

#if WITH_DEV_AUTOMATION_TESTS

namespace AIAssistantHostServicesTest
{
	// The request a page sends for a settings section.
	UE::AIAssistant::FOpenSettingsRequest SettingsRequest(
		const TCHAR* Container, const TCHAR* Category, const TCHAR* Section)
	{
		UE::AIAssistant::FOpenSettingsRequest Request;
		Request.Container = Container;
		Request.Category = Category;
		Request.Section = Section;
		return Request;
	}

	// Whether the editor resolves the section a page names.
	bool HasSettingsSection(const TCHAR* Container, const TCHAR* Category, const TCHAR* Section)
	{
		return UE::AIAssistant::FindSettingsSection(
			SettingsRequest(Container, Category, Section)).IsSet();
	}

	// Return the only server in an ACP server array, or null for any other shape.
	TSharedPtr<FJsonObject> ParseOnlyMcpServer(const TOptional<FString>& RawJson)
	{
		TArray<TSharedPtr<FJsonValue>> Servers;
		const TSharedPtr<FJsonObject>* Server = nullptr;
		if (!RawJson.IsSet()
			|| !FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(RawJson.GetValue()), Servers)
			|| Servers.Num() != 1
			|| !Servers[0]->TryGetObject(Server))
		{
			return nullptr;
		}
		return *Server;
	}

	// Stop the MCP server for a test and let the test change its settings, then put both back.
	class FScopedMcpServerState
	{
	public:
		explicit FScopedMcpServerState(IModelContextProtocolModule& InModule) :
			Module(InModule),
			Settings(*GetMutableDefault<UModelContextProtocolSettings>()),
			OriginalPort(Settings.ServerPortNumber),
			OriginalUrlPath(Settings.ServerUrlPath)
		{
			if (const FModelContextProtocolServer* Server = Module.GetServer(); Server != nullptr && Server->IsRunning())
			{
				RunningPort = Server->GetPort();
				RunningUrlPath = Server->GetUrlPath();
			}
			Module.StopServer();
		}

		~FScopedMcpServerState()
		{
			Module.StopServer();
			Settings.ServerPortNumber = OriginalPort;
			Settings.ServerUrlPath = OriginalUrlPath;
			if (RunningPort.IsSet())
			{
				Module.StartServer(RunningPort.GetValue(), RunningUrlPath);
			}
		}

		IModelContextProtocolModule& Module;
		UModelContextProtocolSettings& Settings;

	private:
		uint32 OriginalPort;
		FString OriginalUrlPath;
		TOptional<uint32> RunningPort;
		FString RunningUrlPath;
	};
}

BEGIN_DEFINE_SPEC(FAIAssistantHostServicesTest, "AIAssistant.Assistant.HostServices", AIAssistantTest::Flags)
END_DEFINE_SPEC(FAIAssistantHostServicesTest)

void FAIAssistantHostServicesTest::Define()
{
	using namespace UE::AIAssistant;

	It(TEXT("sets the embedded EDA analytics identity"), [this]
	{
		const FWebHostServices HostServices = CreateEditorWebApplicationHostServices();
		TestEqualSensitive(TEXT("embedded client name"), HostServices.ToolCallClientName, TEXT("EpicDeveloperAssistantEmbedded"));
	});

	It(TEXT("creates the agent undo backend when the dev options do not mention it"), [this]
	{
		FWebHostServices HostServices = CreateEditorWebApplicationHostServices();
		TSharedPtr<IAgentStagingBackend> Backend = HostServices.CreateStagingBackend(FString());
		if (TestTrue(TEXT("StagingBackendCreated"), Backend.IsValid()))
		{
			TestEqual(TEXT("BackendName"), Backend->GetBackendName(), FName(TEXT("AgentUndo")));
		}
	});

	It(TEXT("creates the agent undo backend when the dev option is not a boolean"), [this]
	{
		FWebHostServices HostServices = CreateEditorWebApplicationHostServices();
		TSharedPtr<IAgentStagingBackend> Backend =
			HostServices.CreateStagingBackend(TEXT(R"json({"EnableAgentUndoQueue": "off"})json"));
		if (TestTrue(TEXT("StagingBackendCreated"), Backend.IsValid()))
		{
			TestEqual(TEXT("BackendName"), Backend->GetBackendName(), FName(TEXT("AgentUndo")));
		}
	});

	It(TEXT("does not create a staging backend when the agent undo queue is turned off"), [this]
	{
		FWebHostServices HostServices = CreateEditorWebApplicationHostServices();
		TestFalse(TEXT("StagingBackendAbsent"),
			HostServices.CreateStagingBackend(TEXT(R"json({"EnableAgentUndoQueue": false})json")).IsValid());
	});

	It(TEXT("creates the sandbox backend alone when the agent undo queue is turned off"), [this]
	{
		FWebHostServices HostServices = CreateEditorWebApplicationHostServices();
		TSharedPtr<IAgentStagingBackend> Backend = HostServices.CreateStagingBackend(
			TEXT(R"json({"EnableSandbox": true, "EnableAgentUndoQueue": false})json"));
		if (TestTrue(TEXT("StagingBackendCreated"), Backend.IsValid()))
		{
			TestEqual(TEXT("BackendName"), Backend->GetBackendName(), FName(TEXT("Sandbox")));
		}
	});

	It(TEXT("creates the agent undo backend"), [this]
	{
		FWebHostServices HostServices = CreateEditorWebApplicationHostServices();
		TSharedPtr<IAgentStagingBackend> Backend = HostServices.CreateStagingBackend(TEXT(R"json({"EnableAgentUndoQueue": true})json"));
		if (TestTrue(TEXT("StagingBackendCreated"), Backend.IsValid()))
		{
			TestEqual(TEXT("BackendName"), Backend->GetBackendName(), FName(TEXT("AgentUndo")));
		}
	});

	It(TEXT("gives the agent undo backend the recorder the agent undo subsystem shares"), [this]
	{
		const UAgentUndoSubsystem* Subsystem =
			GEditor ? GEditor->GetEditorSubsystem<UAgentUndoSubsystem>() : nullptr;
		if (!TestNotNull(TEXT("Subsystem"), Subsystem))
		{
			return;
		}
		const TSharedPtr<UE::ToolsetRegistry::FAgentUndoRecorder> SharedRecorder =
			Subsystem->GetRecorder();
		if (!TestTrue(TEXT("SharedRecorder"), SharedRecorder.IsValid()))
		{
			return;
		}
		FWebHostServices HostServices = CreateEditorWebApplicationHostServices();
		const TSharedPtr<IAgentStagingBackend> Backend =
			HostServices.CreateStagingBackend(TEXT(R"json({"EnableAgentUndoQueue": true})json"));
		if (!TestTrue(TEXT("StagingBackendCreated"), Backend.IsValid())
			|| !TestEqual(TEXT("BackendName"), Backend->GetBackendName(), FName(TEXT("AgentUndo"))))
		{
			return;
		}

		UE::ToolsetRegistry::FAgentUndoRecorder& BackendRecorder =
			StaticCastSharedPtr<FAgentUndoStagingBackend>(Backend)->GetUndoRecorder();

		TestTrue(TEXT("SameRecorder"), &BackendRecorder == SharedRecorder.Get());
	});

	It(TEXT("reports the editor's analytics app id, session id and project id"), [this]
	{
		FWebHostServices HostServices = CreateEditorWebApplicationHostServices();
		const bool bHasAnalyticsContext = static_cast<bool>(HostServices.GetAnalyticsContext);
		if (!TestTrue(TEXT("GetAnalyticsContextSet"), bHasAnalyticsContext))
		{
			return;
		}
		const FWebHostAnalyticsContext AnalyticsContext = HostServices.GetAnalyticsContext();

		FString ExpectedAppId;
		FString ExpectedSessionId;
		if (FEngineAnalytics::IsAvailable())
		{
			const IAnalyticsProviderET& AnalyticsProvider = FEngineAnalytics::GetProvider();
			ExpectedAppId = AnalyticsProvider.GetAppID();
			ExpectedSessionId = AnalyticsProvider.GetSessionID();
		}
		else
		{
			AddInfo(TEXT("Engine analytics is unavailable, so both ids must be empty."));
		}
		TestEqual(TEXT("AppId"), AnalyticsContext.AppId, ExpectedAppId);
		TestEqual(TEXT("SessionId"), AnalyticsContext.SessionId, ExpectedSessionId);
		TestEqual(
			TEXT("ProjectId"), AnalyticsContext.ProjectId,
			GetDefault<UGeneralProjectSettings>()->ProjectID.ToString());
	});

	It(TEXT("subscribes to engine analytics and project id changes"), [this]
	{
		FWebHostServices HostServices = CreateEditorWebApplicationHostServices();
		const bool bCanSubscribe =
			static_cast<bool>(HostServices.SubscribeToAnalyticsContextChanges);
		if (!TestTrue(TEXT("SubscribeToAnalyticsContextChangesSet"), bCanSubscribe))
		{
			return;
		}
		const TArray<UE::ToolsetRegistry::FDelegateHandleRaii> AnalyticsSubscriptions =
			HostServices.SubscribeToAnalyticsContextChanges([]() -> void {});
		TestEqual(TEXT("SubscriptionCount"), AnalyticsSubscriptions.Num(), 3);
		for (const UE::ToolsetRegistry::FDelegateHandleRaii& AnalyticsSubscription :
			AnalyticsSubscriptions)
		{
			TestTrue(TEXT("SubscriptionValid"), AnalyticsSubscription.IsValid());
		}
	});

	It(TEXT("wraps the sandbox backend with the agent undo backend"), [this]
	{
		FWebHostServices HostServices = CreateEditorWebApplicationHostServices();
		TSharedPtr<IAgentStagingBackend> Backend = HostServices.CreateStagingBackend(TEXT(R"json({"EnableSandbox": true, "EnableAgentUndoQueue": true})json"));
		if (TestTrue(TEXT("StagingBackendCreated"), Backend.IsValid()))
		{
			TestEqual(TEXT("BackendName"), Backend->GetBackendName(), FName(TEXT("AgentUndo")));
		}
	});

	It(TEXT("leaves a dirty package unsaved when a tool call succeeds"), [this]
	{
		const FString PackageName = TEXT("/Game/AIAssistantTests/HostServicesDirtyAsset");
		const FString PackageFile = FPackageName::LongPackageNameToFilename(
			PackageName, FPackageName::GetAssetPackageExtension());
		const FString PackageDirectory = FPaths::GetPath(PackageFile);
		const bool bDirectoryExisted = IFileManager::Get().DirectoryExists(*PackageDirectory);
		// SaveDirtyPackages skips packages outside a filtered writable-folder list, so
		// allow this one. Without the allowance a save would skip it and the checks
		// below would pass even if a completion hook still saved.
		FAssetToolsModule& AssetToolsModule =
			FModuleManager::LoadModuleChecked<FAssetToolsModule>("AssetTools");
		const TSharedRef<FPathPermissionList>& WritableFolders =
			AssetToolsModule.Get().GetWritableFolderPermissionList();
		const FName PermissionOwner(TEXT("AIAssistantHostServicesTest"));
		WritableFolders->AddAllowListItem(PermissionOwner, PackageName);

		UPackage* Package = CreatePackage(*PackageName);
		TStrongObjectPtr<UPackage> KeepPackage(Package);
		ON_SCOPE_EXIT
		{
			WritableFolders->RemoveAllowListItem(PermissionOwner, PackageName);
			Package->SetDirtyFlag(false);
			TArray<UObject*> PackageObjects;
			GetObjectsWithPackage(Package, PackageObjects);
			for (UObject* PackageObject : PackageObjects)
			{
				PackageObject->MarkAsGarbage();
			}
			// Remove the file if a save wrote one, so a failing run leaves the project clean.
			IFileManager::Get().Delete(*PackageFile, false, true, true);
			if (!bDirectoryExisted)
			{
				IFileManager::Get().DeleteDirectory(*PackageDirectory, false, false);
			}
		};

		NewObject<UMaterial>(Package, TEXT("HostServicesDirtyAsset"), RF_Public | RF_Standalone);
		Package->MarkPackageDirty();
		if (!TestTrue(TEXT("PackageDirtyBeforeCompletion"), Package->IsDirty()))
		{
			return;
		}

		FWebHostServices HostServices = CreateEditorWebApplicationHostServices();
		if (HostServices.PrepareSuccessfulToolCompletion)
		{
			HostServices.PrepareSuccessfulToolCompletion();
		}
		else
		{
			AddInfo(TEXT("No completion hook is bound, so none ran before the check."));
		}

		TestTrue(TEXT("PackageStillDirty"), Package->IsDirty());
		TestFalse(TEXT("NothingWritten"), IFileManager::Get().FileExists(*PackageFile));
	});

	Describe(TEXT("RevealAsset"), [this]
	{
		It(TEXT("rejects a link that is not an asset path"), [this]
		{
			AddExpectedMessagePlain(TEXT("Can't reveal asset"), ELogVerbosity::Warning);
			CreateEditorWebApplicationHostServices().RevealAsset(TEXT("/Game/AIAssistantTests/Missing."));
		});

		It(TEXT("resolves a short package path to the asset's object path"), [this]
		{
			AddExpectedMessagePlain(TEXT("Asset not found at path: /Game/AIAssistantTests/Missing.Missing"), ELogVerbosity::Warning);
			CreateEditorWebApplicationHostServices().RevealAsset(TEXT("/Game/AIAssistantTests/Missing"));
		});

		It(TEXT("keeps a graph and node in the path"), [this]
		{
			AddExpectedMessagePlain(TEXT("Asset not found at path: /Game/AIAssistantTests/Missing.Missing:EventGraph.K2Node_Event_0"), ELogVerbosity::Warning);
			CreateEditorWebApplicationHostServices().RevealAsset(TEXT("/Game/AIAssistantTests/Missing.Missing:EventGraph.K2Node_Event_0"));
		});

		It(TEXT("decodes percent-encoded names"), [this]
		{
			AddExpectedMessagePlain(TEXT("Asset not found at path: /Game/AIAssistantTests/Missing.Missing:Handle Damage"), ELogVerbosity::Warning);
			CreateEditorWebApplicationHostServices().RevealAsset(TEXT("/Game/AIAssistantTests/Missing.Missing:Handle%20Damage"));
		});

		It(TEXT("shows the asset of a link whose query stops the conversion"), [this]
		{
			AddExpectedMessagePlain(TEXT("Asset not found at path: /Game/AIAssistantTests/Missing.Missing"), ELogVerbosity::Warning);
			CreateEditorWebApplicationHostServices().RevealAsset(TEXT("/Game/AIAssistantTests/Missing.Missing?node=K2Node_Event_0"));
		});

		It(TEXT("shows the asset of a link whose fragment stops the conversion"), [this]
		{
			AddExpectedMessagePlain(TEXT("Asset not found at path: /Game/AIAssistantTests/Missing.Missing"), ELogVerbosity::Warning);
			CreateEditorWebApplicationHostServices().RevealAsset(TEXT("/Game/AIAssistantTests/Missing.Missing#Health"));
		});

		It(TEXT("rejects a link whose asset name is too long for a name"), [this]
		{
			AddExpectedMessagePlain(TEXT("Can't reveal asset"), ELogVerbosity::Warning);
			const FString Name = FString::ChrN(NAME_SIZE, TEXT('A'));
			CreateEditorWebApplicationHostServices().RevealAsset(FString::Printf(TEXT("/Game/%s.%s?node=K2Node_Event_0"), *Name, *Name));
		});

		It(TEXT("shows a link whose package and asset names are each short enough for a name"), [this]
		{
			const FString Package = FString::Printf(TEXT("/Game/%s"), *FString::ChrN(NAME_SIZE / 2, TEXT('P')));
			const FString Name = FString::ChrN(NAME_SIZE / 2, TEXT('A'));
			if (Package.Len() + 1 + Name.Len() > FPlatformMisc::GetMaxPathLength())
			{
				AddInfo(TEXT("Skipped because the platform's path length, without long path support, rejects the path first."));
				return;
			}
			AddExpectedMessagePlain(FString::Printf(TEXT("Asset not found at path: %s.%s"), *Package, *Name), ELogVerbosity::Warning);
			CreateEditorWebApplicationHostServices().RevealAsset(FString::Printf(TEXT("%s.%s?node=K2Node_Event_0"), *Package, *Name));
		});

		It(TEXT("does not load a map for a link inside its level"), [this]
		{
			const FSoftObjectPath MapPath(TEXT("/Engine/Maps/Templates/Template_Default.Template_Default"));
			if (!TestNotNull(TEXT("Editor"), GEditor)
				|| !TestTrue(TEXT("MapInRegistry"), IAssetRegistry::GetChecked().GetAssetByObjectPath(MapPath).IsValid()))
			{
				return;
			}
			const UWorld* EditorWorld = GEditor->GetEditorWorldContext().World();
			CreateEditorWebApplicationHostServices().RevealAsset(TEXT("/Engine/Maps/Templates/Template_Default.Template_Default:PersistentLevel.SomeActor"));
			TestTrue(TEXT("EditorWorldUnchanged"), GEditor->GetEditorWorldContext().World() == EditorWorld);
		});

		const auto TestRevealOpensMaterialEditor = [this](const TCHAR* Link, bool bExpectEditor)
		{
			if (!FApp::CanEverRender())
			{
				AddInfo(TEXT("Skipping: opening an editor requires an active editor UI."));
				return;
			}
			UObject* const Material = LoadObject<UObject>(nullptr, TEXT("/Engine/EngineMaterials/DefaultMaterial.DefaultMaterial"));
			if (!TestNotNull(TEXT("Material"), Material) || !TestNotNull(TEXT("Editor"), GEditor))
			{
				return;
			}
			UAssetEditorSubsystem* const AssetEditors = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
			if (AssetEditors->FindEditorForAsset(Material, /*bFocusIfOpen=*/false))
			{
				AddInfo(TEXT("Skipping: an editor is already open for the material."));
				return;
			}
			ON_SCOPE_EXIT { AssetEditors->CloseAllEditorsForAsset(Material); };
			CreateEditorWebApplicationHostServices().RevealAsset(Link);
			TestEqual(TEXT("EditorOpened"), AssetEditors->FindEditorForAsset(Material, /*bFocusIfOpen=*/false) != nullptr, bExpectEditor);
		};

		It(TEXT("opens the editor of an asset whose link asks to open it"), [TestRevealOpensMaterialEditor]
		{
			TestRevealOpensMaterialEditor(TEXT("/Engine/EngineMaterials/DefaultMaterial?open"), true);
		});

		It(TEXT("opens the editor when open follows another query parameter"), [TestRevealOpensMaterialEditor]
		{
			TestRevealOpensMaterialEditor(TEXT("/Engine/EngineMaterials/DefaultMaterial?node=MaterialExpressionConstant_0&open"), true);
		});

		It(TEXT("only reveals an asset whose query has no open parameter"), [TestRevealOpensMaterialEditor]
		{
			TestRevealOpensMaterialEditor(TEXT("/Engine/EngineMaterials/DefaultMaterial?opened"), false);
		});
	});

	Describe(TEXT("LocateAsset"), [this]
	{
		It(TEXT("rejects a link that is not an asset path"), [this]
		{
			AddExpectedMessagePlain(TEXT("Can't locate asset"), ELogVerbosity::Warning);
			CreateEditorWebApplicationHostServices().LocateAsset(TEXT("/Game/AIAssistantTests/Missing."));
		});

		It(TEXT("decodes percent-encoded names"), [this]
		{
			AddExpectedMessagePlain(TEXT("Asset not found at path: /Game/AIAssistantTests/Missing.Missing:Handle Damage"), ELogVerbosity::Warning);
			CreateEditorWebApplicationHostServices().LocateAsset(TEXT("/Game/AIAssistantTests/Missing.Missing:Handle%20Damage"));
		});

		It(TEXT("drops the property a link names"), [this]
		{
			AddExpectedMessagePlain(TEXT("Asset not found at path: /Game/AIAssistantTests/Missing.Missing:EventGraph"),
				ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Exact);
			CreateEditorWebApplicationHostServices().LocateAsset(TEXT("/Game/AIAssistantTests/Missing.Missing:EventGraph?property=Health"));
		});

		It(TEXT("shows a Blueprint without opening its editor"), [this]
		{
			const TCHAR* const BlueprintPath = TEXT("/Engine/EditorBlueprintResources/StandardMacros.StandardMacros");
			UObject* const Blueprint = LoadObject<UObject>(nullptr, BlueprintPath);
			if (!TestNotNull(TEXT("Blueprint"), Blueprint) || !TestNotNull(TEXT("Editor"), GEditor))
			{
				return;
			}
			UAssetEditorSubsystem* const AssetEditors = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
			if (AssetEditors->FindEditorForAsset(Blueprint, /*bFocusIfOpen=*/false))
			{
				AddInfo(TEXT("Skipping: an editor is already open for the Blueprint."));
				return;
			}
			ON_SCOPE_EXIT { AssetEditors->CloseAllEditorsForAsset(Blueprint); };
			CreateEditorWebApplicationHostServices().LocateAsset(BlueprintPath);
			TestNull(TEXT("EditorOpened"), AssetEditors->FindEditorForAsset(Blueprint, /*bFocusIfOpen=*/false));
		});
	});

	Describe(TEXT("GetMissingSubobjectNotice"), [this]
	{
		const TCHAR* const BlueprintPath = TEXT("/Engine/EditorBlueprintResources/StandardMacros.StandardMacros");

		It(TEXT("names the graph that the loaded Blueprint does not have"), [this, BlueprintPath]
		{
			if (!TestNotNull(TEXT("Blueprint"), LoadObject<UObject>(nullptr, BlueprintPath)))
			{
				return;
			}
			const FString Notice = GetMissingSubobjectNotice(FSoftObjectPath(FString(BlueprintPath) + TEXT(":NoSuchGraph"))).ToString();
			TestTrue(TEXT("NamesGraph"), Notice.Contains(TEXT("NoSuchGraph")));
			TestTrue(TEXT("NamesBlueprint"), Notice.Contains(TEXT("StandardMacros")));
		});

		It(TEXT("cuts a long graph name short"), [this, BlueprintPath]
		{
			if (!TestNotNull(TEXT("Blueprint"), LoadObject<UObject>(nullptr, BlueprintPath)))
			{
				return;
			}
			const FString Notice = GetMissingSubobjectNotice(FSoftObjectPath(FString(BlueprintPath) + TEXT(":") + FString::ChrN(200, TEXT('A')))).ToString();
			TestTrue(TEXT("KeepsStart"), Notice.Contains(FString::ChrN(100, TEXT('A'))));
			TestFalse(TEXT("DropsRest"), Notice.Contains(FString::ChrN(101, TEXT('A'))));
		});

		It(TEXT("is empty for a graph the Blueprint has"), [this, BlueprintPath]
		{
			if (!TestNotNull(TEXT("Blueprint"), LoadObject<UObject>(nullptr, BlueprintPath)))
			{
				return;
			}
			TestTrue(
				TEXT("NoNotice"),
				GetMissingSubobjectNotice(FSoftObjectPath(FString(BlueprintPath) + TEXT(":ForEachLoop"))).IsEmpty());
		});

		It(TEXT("is empty for a path without a subobject"), [this, BlueprintPath]
		{
			TestTrue(TEXT("NoNotice"), GetMissingSubobjectNotice(FSoftObjectPath(BlueprintPath)).IsEmpty());
		});

		It(TEXT("is empty when the asset does not exist"), [this]
		{
			TestTrue(
				TEXT("NoNotice"),
				GetMissingSubobjectNotice(FSoftObjectPath(TEXT("/Game/AIAssistantTests/Missing.Missing:NoSuchGraph"))).IsEmpty());
		});
	});

	It(TEXT("follows the editor's account sign-in"), [this]
	{
		FWebHostServices HostServices = CreateEditorWebApplicationHostServices();
		TestTrue(TEXT("HostSignIn"), HostServices.HostSignIn.IsValid());
	});

	Describe(TEXT("FindEditorMcpServers"), [this]
	{
		using namespace AIAssistantHostServicesTest;

		It(TEXT("gives no server while the MCP server is stopped"), [this]
		{
			IModelContextProtocolModule* Module = IModelContextProtocolModule::Get();
			if (!TestNotNull(TEXT("McpModule"), Module))
			{
				return;
			}
			FScopedMcpServerState State(*Module);

			const FWebHostServices HostServices = CreateEditorWebApplicationHostServices();
			if (TestTrue(TEXT("HasFinder"), static_cast<bool>(HostServices.FindEditorMcpServers)))
			{
				TestFalse(TEXT("HasServers"), HostServices.FindEditorMcpServers().IsSet());
			}
		});

		It(TEXT("gives no server when the MCP server's listener could not start"), [this]
		{
			IModelContextProtocolModule* Module = IModelContextProtocolModule::Get();
			if (!TestNotNull(TEXT("McpModule"), Module))
			{
				return;
			}
			FScopedMcpServerState State(*Module);
			// An in-process bind conflict shares the listener, so a port out of range stands in for a
			// port another editor holds. Either port leaves a server object that is not running.
			AddExpectedError(TEXT("Invalid HTTP listener port"), EAutomationExpectedErrorFlags::Contains, 1);
			AddExpectedError(TEXT("MCP server listener could not start on port"), EAutomationExpectedErrorFlags::Contains, 1);
			Module->StartServer(TNumericLimits<uint16>::Max() + 1, TEXT("/mcp"));
			const FModelContextProtocolServer* FailedServer = Module->GetServer();
			if (!TestTrue(TEXT("ServerNotRunning"), FailedServer != nullptr && !FailedServer->IsRunning()))
			{
				return;
			}

			TestFalse(TEXT("HasServers"), FindEditorMcpServersRawJson().IsSet());
		});

		It(TEXT("describes where the running MCP server listens, over the configured endpoint"), [this]
		{
			IModelContextProtocolModule* Module = IModelContextProtocolModule::Get();
			if (!TestNotNull(TEXT("McpModule"), Module))
			{
				return;
			}
			FScopedMcpServerState State(*Module);
			State.Settings.ServerPortNumber = 30011;
			State.Settings.ServerUrlPath = TEXT("/configured-mcp");
			Module->StartServer(30012, TEXT("/running-mcp"));
			const FModelContextProtocolServer* RunningServer = Module->GetServer();
			if (!TestTrue(TEXT("ServerRunning"), RunningServer != nullptr && RunningServer->IsRunning()))
			{
				return;
			}

			const TSharedPtr<FJsonObject> Server = ParseOnlyMcpServer(FindEditorMcpServersRawJson());
			if (!TestTrue(TEXT("OneServer"), Server.IsValid()))
			{
				return;
			}
			TestEqual(TEXT("Name"), Server->GetStringField(TEXT("name")), FString(TEXT("unreal-mcp")));
			TestEqual(TEXT("Type"), Server->GetStringField(TEXT("type")), FString(TEXT("http")));
			TestEqual(TEXT("Url"), Server->GetStringField(TEXT("url")), FString(TEXT("http://127.0.0.1:30012/running-mcp")));
			const TArray<TSharedPtr<FJsonValue>>* Headers = nullptr;
			if (TestTrue(TEXT("HasHeaders"), Server->TryGetArrayField(TEXT("headers"), Headers))
				&& TestEqual(TEXT("NumHeaders"), Headers->Num(), 1))
			{
				const TSharedPtr<FJsonObject>* Header = nullptr;
				if (TestTrue(TEXT("HeaderIsObject"), (*Headers)[0]->TryGetObject(Header)))
				{
					TestEqual(TEXT("HeaderName"), (*Header)->GetStringField(TEXT("name")), FString(TEXT("X-Unreal-MCP-Client-Host-App")));
					TestEqual(TEXT("HeaderValue"), (*Header)->GetStringField(TEXT("value")), FString(TEXT("AIAssistantPanel")));
				}
			}
		});
	});

	Describe(TEXT("RevealFolder"), [this]
	{
		It(TEXT("rejects a folder that is not in the Content Browser"), [this]
		{
			AddExpectedMessagePlain(TEXT("Content Browser folder not found: /Game/AIAssistantTests/MissingFolder"), ELogVerbosity::Warning);
			CreateEditorWebApplicationHostServices().RevealFolder(TEXT("/Game/AIAssistantTests/MissingFolder"));
		});

		It(TEXT("rejects a path that exceeds the FName length limit"), [this]
		{
			AddExpectedMessagePlain(TEXT("Content Browser folder not found"), ELogVerbosity::Warning);
			CreateEditorWebApplicationHostServices().RevealFolder(TEXT("/Game/") + FString::ChrN(NAME_SIZE, TEXT('a')));
		});

		It(TEXT("rejects a folder that the Content Browser hides"), [this]
		{
			const TCHAR* const Folder = TEXT("/Engine/EngineMaterials");
			const TSharedRef<FPathPermissionList>& VisibleFolders =
				FModuleManager::LoadModuleChecked<FAssetToolsModule>("AssetTools").Get().GetFolderPermissionList();
			const FName PermissionOwner(TEXT("AIAssistantHostServicesTest"));
			VisibleFolders->AddDenyListItem(PermissionOwner, Folder);
			ON_SCOPE_EXIT { VisibleFolders->RemoveDenyListItem(PermissionOwner, Folder); };
			AddExpectedMessagePlain(TEXT("The Content Browser hides folder /Engine/EngineMaterials"), ELogVerbosity::Warning);
			CreateEditorWebApplicationHostServices().RevealFolder(Folder);
		});
	});

	Describe(TEXT("OpenFile"), [this]
	{
		It(TEXT("rejects a relative path"), [this]
		{
			AddExpectedMessagePlain(TEXT("Can't show a relative path"), ELogVerbosity::Warning);
			CreateEditorWebApplicationHostServices().OpenFile(TEXT("Saved/AIAssistantTests/Missing.txt"));
		});

		It(TEXT("looks for a path outside the project instead of refusing it"), [this]
		{
			AddExpectedMessagePlain(TEXT("File not found"), ELogVerbosity::Warning);
			const FString ProjectDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir());
			CreateEditorWebApplicationHostServices().OpenFile(ProjectDir / TEXT("..") / FGuid::NewGuid().ToString() + TEXT(".txt"));
		});

		It(TEXT("rejects a network share path"), [this]
		{
			AddExpectedMessagePlain(TEXT("Can't show a network or device path"), ELogVerbosity::Warning);
			CreateEditorWebApplicationHostServices().OpenFile(TEXT("//server/share/Outside.txt"));
		});
	});

	Describe(TEXT("GetAssetInfo"), [this]
	{
		It(TEXT("reports nothing for a path that names no asset"), [this]
		{
			FWebHostServices HostServices = CreateEditorWebApplicationHostServices();
			TestFalse(TEXT("MissingAssetInfo"), HostServices.GetAssetInfo(TEXT("/Game/AIAssistantTests/MissingAsset")).IsSet());
		});

		It(TEXT("reports nothing for a path that is not an asset path"), [this]
		{
			FWebHostServices HostServices = CreateEditorWebApplicationHostServices();
			TestFalse(TEXT("InvalidPathAssetInfo"), HostServices.GetAssetInfo(TEXT("not a path")).IsSet());
		});

		It(TEXT("reports the asset of a link whose query stops the conversion"), [this]
		{
			FWebHostServices HostServices = CreateEditorWebApplicationHostServices();
			const TOptional<FAssistantAssetInfo> Info = HostServices.GetAssetInfo(TEXT("/Engine/EngineMaterials/DefaultMaterial.DefaultMaterial?node=K2Node_Event_0"));
			if (TestTrue(TEXT("QueryAssetInfo"), Info.IsSet()))
			{
				TestEqual(TEXT("AssetType"), Info->AssetType, FString(TEXT("Material")));
			}
		});

		It(TEXT("reports the asset of a link whose query makes its asset name one that names no asset"), [this]
		{
			FWebHostServices HostServices = CreateEditorWebApplicationHostServices();
			const TOptional<FAssistantAssetInfo> Info = HostServices.GetAssetInfo(TEXT("/Engine/EngineMaterials/DefaultMaterial.DefaultMaterial?details"));
			if (TestTrue(TEXT("QueryAssetInfo"), Info.IsSet()))
			{
				TestEqual(TEXT("AssetType"), Info->AssetType, FString(TEXT("Material")));
			}
		});

		It(TEXT("reports nothing for a link whose asset name is too long for a name"), [this]
		{
			FWebHostServices HostServices = CreateEditorWebApplicationHostServices();
			const FString Name = FString::ChrN(NAME_SIZE, TEXT('A'));
			TestFalse(TEXT("LongNameAssetInfo"), HostServices.GetAssetInfo(FString::Printf(TEXT("/Game/%s.%s?node=K2Node_Event_0"), *Name, *Name)).IsSet());
		});

		It(TEXT("reports that an asset the editor only reveals opens in the Content Browser"), [this]
		{
			const TOptional<FAssistantAssetInfo> Info = CreateEditorWebApplicationHostServices().GetAssetInfo(TEXT("/Engine/EngineMaterials/DefaultMaterial"));
			if (TestTrue(TEXT("AssetInfo"), Info.IsSet()))
			{
				TestTrue(TEXT("OpensInContentBrowser"), Info->bOpensInContentBrowser);
				TestFalse(TEXT("HiddenInContentBrowser"), Info->bHiddenInContentBrowser);
			}
		});

		It(TEXT("names the links whose visibility the Content Browser changes"), [this]
		{
			const FWebHostServices HostServices = CreateEditorWebApplicationHostServices();
			const FString HiddenLink = TEXT("/Engine/EngineMaterials/DefaultMaterial");
			(void)HostServices.GetAssetInfo(HiddenLink);
			(void)HostServices.GetAssetInfo(TEXT("/Engine/BasicShapes/Cube"));
			TArray<FString> ChangedLinks;
			const TArray<UE::ToolsetRegistry::FDelegateHandleRaii> Subscriptions = HostServices.SubscribeToAssetInfoChanges(
				[&HostServices, &ChangedLinks](const TArray<FString>& Links)
				{
					ChangedLinks.Append(Links);
					for (const FString& Link : Links)
					{
						(void)HostServices.GetAssetInfo(Link);
					}
				});
			const TCHAR* const Folder = TEXT("/Engine/EngineMaterials");
			const TSharedRef<FPathPermissionList>& VisibleFolders =
				FModuleManager::LoadModuleChecked<FAssetToolsModule>("AssetTools").Get().GetFolderPermissionList();
			const FName PermissionOwner(TEXT("AIAssistantHostServicesTest"));

			VisibleFolders->AddDenyListItem(PermissionOwner, Folder);
			ON_SCOPE_EXIT { VisibleFolders->RemoveDenyListItem(PermissionOwner, Folder); };
			TestEqual(TEXT("LinksAfterHiding"), ChangedLinks, TArray<FString>{ HiddenLink });

			VisibleFolders->RemoveDenyListItem(PermissionOwner, Folder);
			TestEqual(TEXT("LinksAfterShowing"), ChangedLinks, TArray<FString>{ HiddenLink, HiddenLink });
		});

		It(TEXT("names a link whose package the Content Browser starts to hide"), [this]
		{
			const FWebHostServices HostServices = CreateEditorWebApplicationHostServices();
			const FString HiddenLink = TEXT("/Engine/EngineMaterials/DefaultMaterial");
			(void)HostServices.GetAssetInfo(HiddenLink);
			TArray<FString> ChangedLinks;
			const TArray<UE::ToolsetRegistry::FDelegateHandleRaii> Subscriptions = HostServices.SubscribeToAssetInfoChanges(
				[&ChangedLinks](const TArray<FString>& Links) { ChangedLinks.Append(Links); });
			const FName Package(TEXT("/Engine/EngineMaterials/DefaultMaterial"));
			const TSharedRef<FNamePermissionList>& VisiblePackages =
				FModuleManager::LoadModuleChecked<FAssetToolsModule>("AssetTools").Get().GetAssetPermissionList();
			const FName PermissionOwner(TEXT("AIAssistantHostServicesTest"));

			VisiblePackages->AddDenyListItem(PermissionOwner, Package);
			ON_SCOPE_EXIT { VisiblePackages->RemoveDenyListItem(PermissionOwner, Package); };

			TestEqual(TEXT("ChangedLinks"), ChangedLinks, TArray<FString>{ HiddenLink });
		});

		It(TEXT("names a link whose class the Content Browser starts to hide"), [this]
		{
			const FWebHostServices HostServices = CreateEditorWebApplicationHostServices();
			const FString HiddenLink = TEXT("/Engine/EngineMaterials/DefaultMaterial");
			(void)HostServices.GetAssetInfo(HiddenLink);
			TArray<FString> ChangedLinks;
			const TArray<UE::ToolsetRegistry::FDelegateHandleRaii> Subscriptions = HostServices.SubscribeToAssetInfoChanges(
				[&ChangedLinks](const TArray<FString>& Links) { ChangedLinks.Append(Links); });
			const FString Class = UMaterial::StaticClass()->GetClassPathName().ToString();
			const TSharedRef<FPathPermissionList>& VisibleClasses =
				FModuleManager::LoadModuleChecked<FAssetToolsModule>("AssetTools").Get().GetAssetClassPathPermissionList(EAssetClassAction::ViewAsset);
			const FName PermissionOwner(TEXT("AIAssistantHostServicesTest"));

			VisibleClasses->AddDenyListItem(PermissionOwner, Class);
			ON_SCOPE_EXIT { VisibleClasses->RemoveDenyListItem(PermissionOwner, Class); };

			TestEqual(TEXT("ChangedLinks"), ChangedLinks, TArray<FString>{ HiddenLink });
		});

		It(TEXT("names a link that an alias in a visible folder starts to show"), [this]
		{
			const TCHAR* const Folder = TEXT("/Engine/EngineMaterials");
			const TSharedRef<FPathPermissionList>& VisibleFolders =
				FModuleManager::LoadModuleChecked<FAssetToolsModule>("AssetTools").Get().GetFolderPermissionList();
			const FName PermissionOwner(TEXT("AIAssistantHostServicesTest"));
			VisibleFolders->AddDenyListItem(PermissionOwner, Folder);
			ON_SCOPE_EXIT { VisibleFolders->RemoveDenyListItem(PermissionOwner, Folder); };
			const FWebHostServices HostServices = CreateEditorWebApplicationHostServices();
			const FString AliasedLink = TEXT("/Engine/EngineMaterials/DefaultMaterial");
			(void)HostServices.GetAssetInfo(AliasedLink);
			TArray<FString> ChangedLinks;
			const TArray<UE::ToolsetRegistry::FDelegateHandleRaii> Subscriptions = HostServices.SubscribeToAssetInfoChanges(
				[&HostServices, &ChangedLinks](const TArray<FString>& Links)
				{
					ChangedLinks.Append(Links);
					for (const FString& Link : Links)
					{
						(void)HostServices.GetAssetInfo(Link);
					}
				});
			UContentBrowserDataSubsystem* const ContentBrowserData = IContentBrowserDataModule::Get().GetSubsystem();
			const TStrongObjectPtr<UAIAssistantTestAliasDataSource> AliasSource(NewObject<UAIAssistantTestAliasDataSource>());
			AliasSource->Initialize();
			ContentBrowserData->ActivateDataSource(AliasSource->GetFName());
			ON_SCOPE_EXIT { AliasSource->Shutdown(); };
			FTSTicker::GetCoreTicker().Tick(1.0f);
			FTSTicker::GetCoreTicker().Tick(1.0f);
			TestEqual(TEXT("LinksBeforeAlias"), ChangedLinks, TArray<FString>());

			AliasSource->AddAlias(
				FSoftObjectPath(TEXT("/Engine/EngineMaterials/DefaultMaterial.DefaultMaterial")), TEXT("/Engine/BasicShapes/DefaultMaterial"));
			FTSTicker::GetCoreTicker().Tick(1.0f);

			TestEqual(TEXT("LinksAfterAlias"), ChangedLinks, TArray<FString>{ AliasedLink });
		});

		It(TEXT("reports that the Content Browser hides an asset"), [this]
		{
			const TCHAR* const Folder = TEXT("/Engine/EngineMaterials");
			const TSharedRef<FPathPermissionList>& VisibleFolders =
				FModuleManager::LoadModuleChecked<FAssetToolsModule>("AssetTools").Get().GetFolderPermissionList();
			const FName PermissionOwner(TEXT("AIAssistantHostServicesTest"));
			VisibleFolders->AddDenyListItem(PermissionOwner, Folder);
			ON_SCOPE_EXIT { VisibleFolders->RemoveDenyListItem(PermissionOwner, Folder); };

			const TOptional<FAssistantAssetInfo> Info = CreateEditorWebApplicationHostServices().GetAssetInfo(TEXT("/Engine/EngineMaterials/DefaultMaterial"));
			if (TestTrue(TEXT("AssetInfo"), Info.IsSet()))
			{
				TestTrue(TEXT("HiddenInContentBrowser"), Info->bHiddenInContentBrowser);
				TestFalse(TEXT("OpensInContentBrowser"), Info->bOpensInContentBrowser);
				TestEqual(TEXT("AssetType"), Info->AssetType, FString(TEXT("Material")));
			}
		});

		It(TEXT("reports that the Content Browser hides an asset whose link asks to open its editor"), [this]
		{
			const TCHAR* const Folder = TEXT("/Engine/EngineMaterials");
			const TSharedRef<FPathPermissionList>& VisibleFolders =
				FModuleManager::LoadModuleChecked<FAssetToolsModule>("AssetTools").Get().GetFolderPermissionList();
			const FName PermissionOwner(TEXT("AIAssistantHostServicesTest"));
			VisibleFolders->AddDenyListItem(PermissionOwner, Folder);
			ON_SCOPE_EXIT { VisibleFolders->RemoveDenyListItem(PermissionOwner, Folder); };

			const TOptional<FAssistantAssetInfo> Info = CreateEditorWebApplicationHostServices().GetAssetInfo(TEXT("/Engine/EngineMaterials/DefaultMaterial?open"));
			if (TestTrue(TEXT("AssetInfo"), Info.IsSet()))
			{
				TestTrue(TEXT("HiddenInContentBrowser"), Info->bHiddenInContentBrowser);
			}
		});

		It(TEXT("doesn't report as hidden a link that opens an editor for an asset the Content Browser hides"), [this]
		{
			const TSharedRef<FPathPermissionList>& VisibleFolders =
				FModuleManager::LoadModuleChecked<FAssetToolsModule>("AssetTools").Get().GetFolderPermissionList();
			const FName PermissionOwner(TEXT("AIAssistantHostServicesTest"));
			VisibleFolders->AddDenyListItem(PermissionOwner, TEXT("/Engine/EngineMaterials"));
			VisibleFolders->AddDenyListItem(PermissionOwner, TEXT("/Engine/EditorBlueprintResources"));
			ON_SCOPE_EXIT { VisibleFolders->UnregisterOwner(PermissionOwner); };

			const FWebHostServices HostServices = CreateEditorWebApplicationHostServices();
			for (const TCHAR* const Link : {
				TEXT("/Engine/EditorBlueprintResources/StandardMacros"),
				TEXT("/Engine/EngineMaterials/DefaultMaterial.DefaultMaterial:SomeExpression") })
			{
				const TOptional<FAssistantAssetInfo> Info = HostServices.GetAssetInfo(Link);
				if (TestTrue(Link, Info.IsSet()))
				{
					TestFalse(Link, Info->bHiddenInContentBrowser);
				}
			}
		});

		It(TEXT("names the editor that open opens for an asset the Content Browser only reveals"), [this]
		{
			const TOptional<FAssistantAssetInfo> Info = CreateEditorWebApplicationHostServices().GetAssetInfo(TEXT("/Engine/EngineMaterials/DefaultMaterial"));
			if (TestTrue(TEXT("AssetInfo"), Info.IsSet()) && TestTrue(TEXT("EditorName"), Info->EditorName.IsSet()))
			{
				TestEqual(TEXT("EditorName"), Info->EditorName.GetValue(), FString(TEXT("Material")));
			}
		});

		It(TEXT("reports that a link asking to open an asset opens its editor"), [this]
		{
			const TOptional<FAssistantAssetInfo> Info = CreateEditorWebApplicationHostServices().GetAssetInfo(TEXT("/Engine/EngineMaterials/DefaultMaterial?open"));
			if (TestTrue(TEXT("AssetInfo"), Info.IsSet()))
			{
				TestFalse(TEXT("OpensInContentBrowser"), Info->bOpensInContentBrowser);
				TestFalse(TEXT("EditorName"), Info->EditorName.IsSet());
			}
		});

		It(TEXT("reports that a link asking to open an asset opens its editor when open follows another query parameter"), [this]
		{
			const TOptional<FAssistantAssetInfo> Info = CreateEditorWebApplicationHostServices().GetAssetInfo(TEXT("/Engine/EngineMaterials/DefaultMaterial?node=MaterialExpressionConstant_0&open"));
			if (TestTrue(TEXT("AssetInfo"), Info.IsSet()))
			{
				TestFalse(TEXT("OpensInContentBrowser"), Info->bOpensInContentBrowser);
			}
		});

		It(TEXT("names the editor for a link whose query has no open parameter"), [this]
		{
			const TOptional<FAssistantAssetInfo> Info = CreateEditorWebApplicationHostServices().GetAssetInfo(TEXT("/Engine/EngineMaterials/DefaultMaterial?opened"));
			if (TestTrue(TEXT("AssetInfo"), Info.IsSet()))
			{
				TestTrue(TEXT("OpensInContentBrowser"), Info->bOpensInContentBrowser);
				TestTrue(TEXT("EditorName"), Info->EditorName.IsSet());
			}
		});

		It(TEXT("names no editor for a Blueprint, which already opens its editor, or for a map, which ?open only reveals"), [this]
		{
			const FWebHostServices HostServices = CreateEditorWebApplicationHostServices();
			const TOptional<FAssistantAssetInfo> BlueprintInfo = HostServices.GetAssetInfo(TEXT("/Engine/EditorBlueprintResources/StandardMacros.StandardMacros"));
			if (TestTrue(TEXT("BlueprintInfo"), BlueprintInfo.IsSet()))
			{
				TestFalse(TEXT("BlueprintEditorName"), BlueprintInfo->EditorName.IsSet());
			}
			const TOptional<FAssistantAssetInfo> MapInfo = HostServices.GetAssetInfo(TEXT("/Engine/Maps/Templates/Template_Default"));
			if (TestTrue(TEXT("MapInfo"), MapInfo.IsSet()))
			{
				TestFalse(TEXT("MapEditorName"), MapInfo->EditorName.IsSet());
			}
			const TOptional<FAssistantAssetInfo> OpenMapInfo = HostServices.GetAssetInfo(TEXT("/Engine/Maps/Templates/Template_Default?open"));
			if (TestTrue(TEXT("OpenMapInfo"), OpenMapInfo.IsSet()))
			{
				TestTrue(TEXT("OpenMapOpensInContentBrowser"), OpenMapInfo->bOpensInContentBrowser);
				TestFalse(TEXT("OpenMapEditorName"), OpenMapInfo->EditorName.IsSet());
			}
		});

		It(TEXT("reports that a link inside an asset opens its editor"), [this]
		{
			const TOptional<FAssistantAssetInfo> Info = CreateEditorWebApplicationHostServices().GetAssetInfo(TEXT("/Engine/EngineMaterials/DefaultMaterial.DefaultMaterial:SomeExpression"));
			if (TestTrue(TEXT("AssetInfo"), Info.IsSet()))
			{
				TestFalse(TEXT("OpensInContentBrowser"), Info->bOpensInContentBrowser);
			}
		});

		It(TEXT("reports that a Blueprint opens its editor"), [this]
		{
			const TOptional<FAssistantAssetInfo> Info = CreateEditorWebApplicationHostServices().GetAssetInfo(TEXT("/Engine/EditorBlueprintResources/StandardMacros.StandardMacros"));
			if (TestTrue(TEXT("AssetInfo"), Info.IsSet()))
			{
				TestFalse(TEXT("OpensInContentBrowser"), Info->bOpensInContentBrowser);
			}
		});

		It(TEXT("reports an asset's type and its package thumbnail as an opaque PNG"), [this]
		{
			UObject* Asset = FSoftObjectPath(TEXT("/Engine/EngineMaterials/DefaultMaterial.DefaultMaterial")).TryLoad();
			if (!TestNotNull(TEXT("Asset"), Asset))
			{
				return;
			}
			UPackage* Package = Asset->GetPackage();
			const FString FullName = Asset->GetFullName();
			TOptional<FObjectThumbnail> PreviousThumbnail;
			if (const FObjectThumbnail* CachedThumbnail = ThumbnailTools::GetThumbnailForObject(Asset))
			{
				PreviousThumbnail = *CachedThumbnail;
			}
			ON_SCOPE_EXIT
			{
				if (PreviousThumbnail.IsSet())
				{
					ThumbnailTools::CacheThumbnail(FullName, &PreviousThumbnail.GetValue(), Package);
				}
				else
				{
					Package->AccessThumbnailMap().Remove(FName(*UClass::ConvertFullNameToShortTypeFullName(FullName)));
				}
			};

			// Two BGRA pixels with alpha left at zero, as some thumbnail renderers leave it.
			FObjectThumbnail Thumbnail;
			Thumbnail.SetImageSize(2, 1);
			Thumbnail.AccessImageData() = { 10, 20, 30, 0, 40, 50, 60, 0 };
			ThumbnailTools::CacheThumbnail(FullName, &Thumbnail, Package);

			const TOptional<FAssistantAssetInfo> Info = CreateEditorWebApplicationHostServices().GetAssetInfo(TEXT("/Engine/EngineMaterials/DefaultMaterial"));
			if (!TestTrue(TEXT("AssetInfo"), Info.IsSet()))
			{
				return;
			}
			TestEqual(TEXT("FullPath"), Info->FullPath, FString(TEXT("/Engine/EngineMaterials/DefaultMaterial")));
			TestEqual(TEXT("AssetType"), Info->AssetType, FString(TEXT("Material")));
			const FString DataUrlPrefix = TEXT("data:image/png;base64,");
			if (!TestTrue(TEXT("PngDataUrl"), Info->Thumbnail.StartsWith(DataUrlPrefix)))
			{
				return;
			}
			TArray<uint8> Png;
			FImage Image;
			if (!TestTrue(TEXT("Base64"), FBase64::Decode(Info->Thumbnail.RightChop(DataUrlPrefix.Len()), Png))
				|| !TestTrue(TEXT("Png"), FImageUtils::DecompressImage(Png.GetData(), Png.Num(), Image))
				|| !TestEqual(TEXT("Width"), Image.SizeX, 2)
				|| !TestEqual(TEXT("Height"), Image.SizeY, 1)
				|| !TestTrue(TEXT("BGRA8"), Image.Format == ERawImageFormat::BGRA8))
			{
				return;
			}
			const TArrayView64<FColor> Pixels = Image.AsBGRA8();
			TestEqual(TEXT("FirstPixel"), Pixels[0], FColor(30, 20, 10, 255));
			TestEqual(TEXT("SecondPixel"), Pixels[1], FColor(60, 50, 40, 255));
		});

		It(TEXT("reports the in-memory thumbnail of an asset that has never been saved"), [this]
		{
			UPackage* Package = CreatePackage(TEXT("/Game/AIAssistantTests/UnsavedThumbnailMaterial"));
			UMaterial* Asset = NewObject<UMaterial>(Package, TEXT("UnsavedThumbnailMaterial"), RF_Public | RF_Standalone | RF_Transient);
			FAssetRegistryModule::AssetCreated(Asset);
			ON_SCOPE_EXIT
			{
				FAssetRegistryModule::AssetDeleted(Asset);
				Asset->ClearFlags(RF_Public | RF_Standalone);
				Asset->MarkAsGarbage();
				Package->MarkAsGarbage();
			};

			FObjectThumbnail Thumbnail;
			Thumbnail.SetImageSize(1, 1);
			Thumbnail.AccessImageData() = { 10, 20, 30, 255 };
			ThumbnailTools::CacheThumbnail(Asset->GetFullName(), &Thumbnail, Package);

			const TOptional<FAssistantAssetInfo> Info = CreateEditorWebApplicationHostServices().GetAssetInfo(TEXT("/Game/AIAssistantTests/UnsavedThumbnailMaterial"));
			if (!TestTrue(TEXT("AssetInfo"), Info.IsSet()))
			{
				return;
			}
			TestTrue(TEXT("PngDataUrl"), Info->Thumbnail.StartsWith(TEXT("data:image/png;base64,")));
		});
	});

	Describe(TEXT("IsTextFile"), [this]
	{
		const FString TestDirectory = FPaths::ConvertRelativePathToFull(FPaths::Combine(
			FPaths::ProjectSavedDir(), TEXT("AIAssistantTests"), TEXT("IsTextFile"), FGuid::NewGuid().ToString()));
		const auto WriteBytes = [this, TestDirectory](const TCHAR* Name, TArray<uint8> Bytes) -> FString
		{
			const FString Path = FPaths::Combine(TestDirectory, Name);
			TestTrue(Name, FFileHelper::SaveArrayToFile(Bytes, *Path));
			return Path;
		};

		AfterEach([TestDirectory]
		{
			IFileManager::Get().DeleteDirectory(*TestDirectory, /*RequireExists*/ false, /*Tree*/ true);
		});

		It(TEXT("takes text whatever its extension, including UTF-8 and empty files"), [this, WriteBytes]
		{
			const TArray<uint8> Ascii = {'p', 'r', 'i', 'n', 't', '(', '1', ')', '\n'};
			const TArray<uint8> Utf8WithByteOrderMark = {0xef, 0xbb, 0xbf, 'c', 'a', 'f', 0xc3, 0xa9};
			TestTrue(TEXT("Python"), IsTextFile(WriteBytes(TEXT("Script.py"), Ascii)));
			TestTrue(TEXT("NoExtension"), IsTextFile(WriteBytes(TEXT(".gitignore"), Ascii)));
			TestTrue(TEXT("Utf8"), IsTextFile(WriteBytes(TEXT("Notes.md"), Utf8WithByteOrderMark)));
			TestTrue(TEXT("Empty"), IsTextFile(WriteBytes(TEXT("Empty.verse"), {})));
		});

		It(TEXT("takes UTF-16 text, which holds zero bytes, by its byte-order mark"), [this, WriteBytes]
		{
			TestTrue(TEXT("LittleEndian"), IsTextFile(WriteBytes(TEXT("Wide.txt"), {0xff, 0xfe, 'h', 0, 'i', 0})));
			TestTrue(TEXT("BigEndian"), IsTextFile(WriteBytes(TEXT("WideBig.txt"), {0xfe, 0xff, 0, 'h', 0, 'i'})));
		});

		It(TEXT("leaves a binary file, which chips show in its folder"), [this, WriteBytes]
		{
			const TArray<uint8> PngHeader = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n', 0, 0, 0, 0x0d, 'I', 'H', 'D', 'R'};
			TestFalse(TEXT("Png"), IsTextFile(WriteBytes(TEXT("Image.png"), PngHeader)));
			TestFalse(TEXT("TextExtension"), IsTextFile(WriteBytes(TEXT("Disguised.txt"), PngHeader)));
		});

		It(TEXT("leaves a file it cannot read"), [this, TestDirectory]
		{
			TestFalse(TEXT("Missing"), IsTextFile(FPaths::Combine(TestDirectory, TEXT("Missing.py"))));
		});
	});

	Describe(TEXT("IsLocalPath"), [this]
	{
		It(TEXT("takes a path on a local drive anywhere"), [this]
		{
#if PLATFORM_WINDOWS
			for (const TCHAR* Path : {TEXT("C:/Users/Name/Desktop/Notes.txt"), TEXT("D:\\Repos\\Tool\\main.py"), TEXT("C:/Files/Console.verse")})
#else
			for (const TCHAR* Path : {TEXT("/Users/name/Desktop/Notes.txt"), TEXT("/Users/name/Island/Con.verse")})
#endif
			{
				TestTrue(Path, IsLocalPath(Path));
			}
		});

		It(TEXT("refuses a network or device path"), [this]
		{
			for (const TCHAR* Path : {TEXT("\\\\server\\share\\a.txt"), TEXT("//server/share/a.txt"), TEXT("\\\\server@SSL\\DavWWWRoot\\a.txt"), TEXT("\\\\.\\pipe\\name"), TEXT("\\\\?\\C:\\a.txt")})
			{
				TestFalse(Path, IsLocalPath(Path));
			}
		});

#if PLATFORM_WINDOWS
		It(TEXT("refuses a path that does not start at a drive's root on Windows"), [this]
		{
			for (const TCHAR* Path : {TEXT("/Users/name/a.txt"), TEXT("\\/server/a.txt"), TEXT("C:a.txt")})
			{
				TestFalse(Path, IsLocalPath(Path));
			}
		});

		It(TEXT("refuses an alternate data stream on Windows"), [this]
		{
			TestFalse(TEXT("Stream"), IsLocalPath(TEXT("C:/Files/Notes.txt:hidden")));
		});
#endif
	});

	Describe(TEXT("IsSafeOnCommandLine"), [this]
	{
		It(TEXT("takes an ordinary path"), [this]
		{
			TestTrue(TEXT("Ordinary"), IsSafeOnCommandLine(TEXT("C:/Users/Name/My Island/Device (1).verse")));
		});

		It(TEXT("refuses characters that a command line could interpret"), [this]
		{
			for (const TCHAR* Path : {TEXT("C:/a\" & calc.py"), TEXT("C:/%PATH%.py"), TEXT("C:/a & calc.py"), TEXT("C:/a | b.py"), TEXT("C:/a^b.py"), TEXT("C:/a<b>.py"), TEXT("C:/line\nbreak.py"),
				TEXT("C:/a\".py"), TEXT("C:/a<b.py"), TEXT("C:/a>b.py")})
			{
				TestFalse(Path, IsSafeOnCommandLine(Path));
			}
		});
	});

	Describe(TEXT("ShouldOpenInBrowser"), [this]
	{
		It(TEXT("opens an HTML file in the browser, without regard to case"), [this]
		{
			for (const TCHAR* Path : {TEXT("C:/Saved/Report/index.html"), TEXT("C:/Saved/Report/Page.HTM")})
			{
				TestTrue(Path, ShouldOpenInBrowser(Path));
			}
		});

		It(TEXT("leaves other files, including ones a browser could run, to the other checks"), [this]
		{
			for (const TCHAR* Path : {TEXT("C:/Saved/Notes.txt"), TEXT("C:/Saved/App.hta"), TEXT("C:/Saved/Page.html.bat"), TEXT("C:/Saved/Style.css")})
			{
				TestFalse(Path, ShouldOpenInBrowser(Path));
			}
		});
	});

	Describe(TEXT("ShouldOpenInCodeEditor"), [this]
	{
		const FString TestDirectory = FPaths::ConvertRelativePathToFull(FPaths::Combine(
			FPaths::ProjectSavedDir(), TEXT("AIAssistantTests"), TEXT("ShouldOpenInCodeEditor"), FGuid::NewGuid().ToString()));
		const auto WriteText = [this, TestDirectory](const TCHAR* Name) -> FString
		{
			const FString Path = FPaths::Combine(TestDirectory, Name);
			TestTrue(Name, FFileHelper::SaveStringToFile(TEXT("print('hello')"), *Path));
			return Path;
		};
		const FName VisualStudio(TEXT("VisualStudioSourceCodeAccessor"));
		const FName Xcode(TEXT("XCodeSourceCodeAccessor"));
		const FName VisualStudioCode(TEXT("VisualStudioCode"));

		AfterEach([TestDirectory]
		{
			IFileManager::Get().DeleteDirectory(*TestDirectory, /*RequireExists*/ false, /*Tree*/ true);
		});

		It(TEXT("opens a text file of any type in a code editor without a default-application fallback"), [this, WriteText, VisualStudioCode]
		{
			for (const TCHAR* Name : {TEXT("Script.py"), TEXT("Page.html"), TEXT("Run.bat"), TEXT("Device.verse")})
			{
				TestTrue(Name, ShouldOpenInCodeEditor(WriteText(Name), VisualStudioCode));
			}
		});

		It(TEXT("leaves a type off the safe list to the file browser in Visual Studio or Xcode, but opens it elsewhere"), [this, WriteText, VisualStudio, Xcode, VisualStudioCode]
		{
			for (const TCHAR* Name : {TEXT("Script.py"), TEXT("Run.bat"), TEXT("Setup.ps1"), TEXT("Tool.js"), TEXT("Script.lua"), TEXT("Plugin.uplugin"), TEXT("Script.tcl")})
			{
				const FString Path = WriteText(Name);
				TestFalse(Name, ShouldOpenInCodeEditor(Path, VisualStudio));
				TestTrue(Name, ShouldOpenInCodeEditor(Path, VisualStudioCode));
			}
			TestFalse(TEXT("Xcode"), ShouldOpenInCodeEditor(WriteText(TEXT("Run.command")), Xcode));
		});

		It(TEXT("leaves a script to the file browser when Visual Studio is selected by version"), [this, WriteText]
		{
			for (const TCHAR* Accessor : {TEXT("VisualStudio2022"), TEXT("VisualStudio2026")})
			{
				TestFalse(Accessor, ShouldOpenInCodeEditor(WriteText(TEXT("Run.bat")), FName(Accessor)));
			}
		});

		It(TEXT("opens a type on the safe list in Visual Studio, without regard to case"), [this, WriteText, VisualStudio]
		{
			for (const TCHAR* Name : {TEXT("Page.html"), TEXT("Notes.TXT"), TEXT("Actor.cpp"), TEXT("Actor.inl"), TEXT("Shader.hlsl"), TEXT("Device.verse")})
			{
				TestTrue(Name, ShouldOpenInCodeEditor(WriteText(Name), VisualStudio));
			}
		});

		It(TEXT("leaves a binary file or a path a command line could misread to the file browser"), [this, TestDirectory, WriteText, VisualStudioCode]
		{
			const FString Image = FPaths::Combine(TestDirectory, TEXT("Image.png"));
			TestTrue(TEXT("WriteImage"), FFileHelper::SaveArrayToFile(TArray<uint8>{0x89, 'P', 'N', 'G', 0, 0, 0, 0x0d}, *Image));
			TestFalse(TEXT("Binary"), ShouldOpenInCodeEditor(Image, VisualStudioCode));
			TestFalse(TEXT("Ampersand"), ShouldOpenInCodeEditor(WriteText(TEXT("a & b.txt")), VisualStudioCode));
		});
	});

	Describe(TEXT("WriteCodeEditorSnippet"), [this]
	{
		It(TEXT("saves a snippet as text when the code editor could run its language"), [this]
		{
			const FString Path = WriteCodeEditorSnippet(TEXT("print(1)"), TEXT("python"), FName(TEXT("VisualStudioSourceCodeAccessor")));
			ON_SCOPE_EXIT
			{
				IFileManager::Get().Delete(*Path);
			};
			TestEqual(TEXT("Extension"), FPaths::GetExtension(Path), FString(TEXT("txt")));
			const FString Other = WriteCodeEditorSnippet(TEXT("print(1)"), TEXT("python"), FName(TEXT("VisualStudioCode")));
			ON_SCOPE_EXIT
			{
				IFileManager::Get().Delete(*Other);
			};
			TestEqual(TEXT("OtherEditor"), FPaths::GetExtension(Other), FString(TEXT("py")));
		});

		It(TEXT("saves the snippet to a file the code editor may open, named for its language"), [this]
		{
			const TCHAR* const Code = TEXT("Hello := class:\n    Greet():void = Print(\"Hi\")\n");
			for (const TPair<const TCHAR*, const TCHAR*> LanguageAndExtension : {
					TPair<const TCHAR*, const TCHAR*>(TEXT("verse"), TEXT("verse")),
					TPair<const TCHAR*, const TCHAR*>(TEXT("python"), TEXT("py")),
					TPair<const TCHAR*, const TCHAR*>(TEXT("CPP"), TEXT("cpp")),
					TPair<const TCHAR*, const TCHAR*>(TEXT("c_sharp"), TEXT("cs"))})
			{
				const FString Path = WriteCodeEditorSnippet(Code, LanguageAndExtension.Key);
				ON_SCOPE_EXIT { IFileManager::Get().Delete(*Path); };
				TestEqual(LanguageAndExtension.Key, FPaths::GetExtension(Path), FString(LanguageAndExtension.Value));
				TestTrue(TEXT("UnderSaved"), FPaths::IsUnderDirectory(
					Path, FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir())));
				FString Saved;
				TestTrue(TEXT("Readable"), FFileHelper::LoadFileToString(Saved, *Path));
				TestEqual(TEXT("Content"), Saved, FString(Code));
			}
		});

		It(TEXT("saves a snippet in a language whose files could run as text"), [this]
		{
			for (const TCHAR* Language : {TEXT("bash"), TEXT("shell"), TEXT("bat"), TEXT("batch"), TEXT("javascript"), TEXT(""), TEXT("../exe")})
			{
				const FString Path = WriteCodeEditorSnippet(TEXT("echo hi"), Language);
				ON_SCOPE_EXIT { IFileManager::Get().Delete(*Path); };
				TestEqual(Language, FPaths::GetExtension(Path), FString(TEXT("txt")));
				TestTrue(TEXT("UnderSaved"), FPaths::IsUnderDirectory(
					Path, FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir())));
			}
		});

		It(TEXT("keeps only the newest snippet files"), [this]
		{
			TArray<FString> Written;
			for (int32 Index = 0; Index < 25; ++Index)
			{
				Written.Add(WriteCodeEditorSnippet(FString::Printf(TEXT("print(%d)"), Index), TEXT("python")));
			}
			// Removes only the files this test wrote and that remain.
			ON_SCOPE_EXIT
			{
				for (const FString& Path : Written)
				{
					IFileManager::Get().Delete(*Path, /*RequireExists*/ false);
				}
			};
			TArray<FString> SnippetFiles;
			IFileManager::Get().FindFiles(SnippetFiles, *FPaths::Combine(FPaths::GetPath(Written.Last()), TEXT("Snippet-*")), true, false);
			TestTrue(FString::Printf(TEXT("At most 20 snippet files, found %d"), SnippetFiles.Num()), SnippetFiles.Num() <= 20);
			TestTrue(TEXT("The newest snippet is kept"), IFileManager::Get().FileExists(*Written.Last()));
			TestFalse(TEXT("The oldest snippet is removed"), IFileManager::Get().FileExists(*Written[0]));
		});

		It(TEXT("refuses a snippet too large to read"), [this]
		{
			TestEqual(TEXT("TooLarge"), WriteCodeEditorSnippet(FString::ChrN(1024 * 1024 + 1, TEXT('a')), TEXT("cpp")), FString());
		});
	});

	Describe(TEXT("FindSettingsSection"), [this]
	{
		using AIAssistantHostServicesTest::HasSettingsSection;
		using AIAssistantHostServicesTest::SettingsRequest;

		It(TEXT("finds the assistant's preferences by the names the editor shows"), [this]
		{
			const TOptional<FSettingsSectionPath> Path = FindSettingsSection(
				SettingsRequest(TEXT("Editor"), TEXT("General"), TEXT("Unreal Assistant")));
			if (!TestTrue(TEXT("Found"), Path.IsSet()))
			{
				return;
			}
			TestEqual(TEXT("Container"), Path->Container, FName(TEXT("Editor")));
			TestEqual(TEXT("Category"), Path->Category, FName(TEXT("General")));
			TestEqual(TEXT("Section"), Path->Section, FName(TEXT("AIAssistantContextUser")));
		});

		It(TEXT("finds a section by its registered name"), [this]
		{
			const TOptional<FSettingsSectionPath> Path = FindSettingsSection(
				SettingsRequest(TEXT("Editor"), TEXT("General"), TEXT("AIAssistantContextUser")));
			if (!TestTrue(TEXT("Found"), Path.IsSet()))
			{
				return;
			}
			TestEqual(TEXT("Section"), Path->Section, FName(TEXT("AIAssistantContextUser")));
		});

		It(TEXT("finds the project settings for the assistant"), [this]
		{
			const TOptional<FSettingsSectionPath> Path = FindSettingsSection(
				SettingsRequest(TEXT("Project"), TEXT("Editor"), TEXT("Unreal Assistant")));
			if (!TestTrue(TEXT("Found"), Path.IsSet()))
			{
				return;
			}
			TestEqual(TEXT("Container"), Path->Container, FName(TEXT("Project")));
			TestEqual(TEXT("Section"), Path->Section, FName(TEXT("AIAssistantContextProject")));
		});

		It(TEXT("matches the names the editor shows without regard to case"), [this]
		{
			const TOptional<FSettingsSectionPath> Path = FindSettingsSection(
				SettingsRequest(TEXT("Project"), TEXT("editor"), TEXT("unreal assistant")));
			if (!TestTrue(TEXT("Found"), Path.IsSet()))
			{
				return;
			}
			TestEqual(TEXT("Section"), Path->Section, FName(TEXT("AIAssistantContextProject")));
		});

		It(TEXT("reports nothing for a section the editor does not have"), [this]
		{
			TestFalse(
				TEXT("UnknownSection"),
				HasSettingsSection(TEXT("Editor"), TEXT("General"), TEXT("No Such Section")));
			TestFalse(
				TEXT("UnknownCategory"),
				HasSettingsSection(
					TEXT("Editor"), TEXT("No Such Category"), TEXT("Unreal Assistant")));
			TestFalse(
				TEXT("UnknownContainer"),
				HasSettingsSection(TEXT("Launcher"), TEXT("General"), TEXT("Unreal Assistant")));
		});
	});

	It(TEXT("makes access tokens from the editor's account sign-in"), [this]
	{
		FWebHostServices HostServices = CreateEditorWebApplicationHostServices();
		TestTrue(TEXT("HostAccessToken"), HostServices.HostAccessToken.IsValid());
	});
}

#endif
