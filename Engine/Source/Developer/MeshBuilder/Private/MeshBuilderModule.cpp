// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "IMeshBuilderModule.h"

#include "Editor/IEditorMeshBuilderProvider.h"
#include "Engine/StaticMesh.h"
#include "IMeshReduction.h"
#include "Logging/LogMacros.h"
#include "Modules/ModuleManager.h"
#include "NaniteBuilder.h"
#include "StaticMeshBuilder.h"
#include "StaticMeshBuildVersion.h"

#if WITH_ENGINE
#include "CoreGlobals.h"
#include "MeshUtilities.h"
#include "SkeletalMeshBuilder.h"
#endif

DEFINE_LOG_CATEGORY_STATIC(LogMeshBuilderModule, Display, All);

static void AppendStaticMeshBuildVersion(FString& DDCKey)
{
#if WITH_ENGINE
	// MeshUtilities makes the version string once, when it starts. The string has the version of the reduction module
	// registered at that time, so making it again here could give another key.
	DDCKey += FModuleManager::LoadModuleChecked<IMeshUtilities>(TEXT("MeshUtilities")).GetVersionString();
#else
	const IMeshReduction* Reduction = UE::MeshBuild::FindStaticMeshReduction();
	DDCKey += UE::MeshBuild::GetBuildVersionString(Reduction ? Reduction->GetVersionString() : FString());
#endif
}

// Engine-facing provider: dispatches each operation through IMeshBuilderModule::GetForPlatform so
// per-platform builder module selection (XSXMeshBuilder etc.) keeps working.
class FEditorMeshBuilderProvider final : public IEditorMeshBuilderProvider
{
public:
	virtual void LoadForPlatform(const ITargetPlatform* TargetPlatform) override
	{
		Find(TargetPlatform);
	}

	virtual void AppendToDDCKey(const ITargetPlatform* TargetPlatform, FString& DDCKey, EMeshBuilderDDCKeyFlags Flags) override
	{
		// The builder versions are the same for every platform, so they don't go to the platform's builder module.
		if (EnumHasAnyFlags(Flags, EMeshBuilderDDCKeyFlags::StaticMeshBuildVersion))
		{
			AppendStaticMeshBuildVersion(DDCKey);
			return;
		}
		if (EnumHasAnyFlags(Flags, EMeshBuilderDDCKeyFlags::NaniteBuildVersion))
		{
			DDCKey += Nanite::IBuilderModule::Get().GetVersionString();
			return;
		}
		if (IMeshBuilderModule* Module = Find(TargetPlatform))
		{
			Module->AppendToDDCKey(DDCKey, Flags);
		}
		else
		{
			// Keeps this key apart from every key of a real build.
			DDCKey += TEXT("NoMeshBuilder");
		}
	}

	virtual bool BuildMesh(const ITargetPlatform* TargetPlatform, FStaticMeshRenderData& OutRenderData, const FStaticMeshBuildParameters& BuildParameters) override
	{
		IMeshBuilderModule* Module = Find(TargetPlatform);
		return Module && Module->BuildMesh(OutRenderData, BuildParameters);
	}

	virtual bool BuildMeshVertexPositions(const ITargetPlatform* TargetPlatform, UObject* StaticMesh, TArray<uint32>& Indices, TArray<FVector3f>& Vertices, FStaticMeshSectionArray& Sections) override
	{
		IMeshBuilderModule* Module = Find(TargetPlatform);
		return Module && Module->BuildMeshVertexPositions(StaticMesh, Indices, Vertices, Sections);
	}

	virtual bool BuildSkeletalMesh(const ITargetPlatform* TargetPlatform, FSkeletalMeshRenderData& OutRenderData, const FSkeletalMeshBuildParameters& SkeletalMeshBuildParameters) override
	{
		IMeshBuilderModule* Module = Find(TargetPlatform);
		return Module && Module->BuildSkeletalMesh(OutRenderData, SkeletalMeshBuildParameters);
	}

	virtual bool BuildSkeletalMeshLODs(const ITargetPlatform* TargetPlatform, FSkeletalMeshRenderData& OutRenderData, USkeletalMesh* SkeletalMesh) override
	{
		// The builder needs the platform itself, where a null platform here means the running platform.
		const ITargetPlatform* BuildPlatform = TargetPlatform ? TargetPlatform : GetTargetPlatformManagerRef().GetRunningTargetPlatform();
		IMeshBuilderModule* Module = Find(TargetPlatform);
		return Module && Module->BuildSkeletalMeshLODs(OutRenderData, SkeletalMesh, BuildPlatform);
	}

	virtual void PostBuildSkeletalMesh(const ITargetPlatform* TargetPlatform, FSkeletalMeshRenderData* SkeletalMeshRenderData, USkinnedAsset* SkinnedAsset) override
	{
		if (IMeshBuilderModule* Module = Find(TargetPlatform))
		{
			Module->PostBuildSkeletalMesh(SkeletalMeshRenderData, SkinnedAsset);
		}
	}

private:
	/**
	 * The builder module of the platform; a null platform is the running platform. With Engine it is never null. A program
	 * without Engine doesn't have the platform builder modules that link Engine: this then logs an error and returns null.
	 */
	static IMeshBuilderModule* Find(const ITargetPlatform* TargetPlatform)
	{
		if (!TargetPlatform)
		{
			return &IMeshBuilderModule::GetForRunningPlatform();
		}
#if !WITH_ENGINE
		const FString ModuleName = TargetPlatform->GetMeshBuilderModuleName().ToString();
		if (!FModuleManager::Get().IsModuleLoaded(*ModuleName) && !FModuleManager::Get().ModuleExists(*ModuleName))
		{
			UE_LOGF(LogMeshBuilderModule, Error, "Cannot build meshes for %ls: this program doesn't have its mesh builder module, %ls.", *TargetPlatform->PlatformName(), *ModuleName);
			return nullptr;
		}
#endif
		return &IMeshBuilderModule::GetForPlatform(TargetPlatform);
	}
};

static FEditorMeshBuilderProvider GEditorMeshBuilderProviderImpl;

class FMeshBuilderModule : public IMeshBuilderModule
{
public:

	FMeshBuilderModule()
	{
	}

	virtual void StartupModule() override
	{
		SetEditorMeshBuilderProvider(&GEditorMeshBuilderProviderImpl);

		// Meshes build on worker threads, which must not load modules.
		FModuleManager::Get().LoadModuleChecked(TEXT("NaniteBuilder"));

#if WITH_ENGINE
		// Suppress warnings from LogSkeletalMeshBuilder on build machines (default remains Log elsewhere).
		if (GIsBuildMachine)
		{
			UE_SET_LOG_VERBOSITY(LogSkeletalMeshBuilder, Error);
		}
#endif
	}

	virtual void ShutdownModule() override
	{
		SetEditorMeshBuilderProvider(nullptr);
	}

	virtual bool BuildMesh(class FStaticMeshRenderData& OutRenderData, const FStaticMeshBuildParameters& BuildParameters) override;

	virtual bool BuildMeshVertexPositions(
		UObject* StaticMesh,
		TArray<uint32>& Indices,
		TArray<FVector3f>& Vertices,
		FStaticMeshSectionArray& Sections) override;

	virtual bool BuildSkeletalMesh(FSkeletalMeshRenderData& OutRenderData, const FSkeletalMeshBuildParameters& SkeletalMeshBuildParameters) override;

	virtual bool BuildSkeletalMeshLODs(FSkeletalMeshRenderData& OutRenderData, USkeletalMesh* SkeletalMesh, const ITargetPlatform* TargetPlatform) override;

private:

};

IMPLEMENT_MODULE(FMeshBuilderModule, MeshBuilder );

bool FMeshBuilderModule::BuildMesh(FStaticMeshRenderData& OutRenderData, const FStaticMeshBuildParameters& BuildParameters)
{
	//Call the static mesh builder
	return FStaticMeshBuilder().Build(OutRenderData, BuildParameters);
}

bool FMeshBuilderModule::BuildMeshVertexPositions(
	UObject* Mesh,
	TArray<uint32>& Indices,
	TArray<FVector3f>& Vertices,
	FStaticMeshSectionArray& Sections)
{
	UStaticMesh* StaticMesh = Cast< UStaticMesh >(Mesh);
	if (StaticMesh)
	{
		//Call the static mesh builder
		return FStaticMeshBuilder().BuildMeshVertexPositions(StaticMesh, Indices, Vertices, Sections);
	}

	// Add some log lines to help identify why BuildMeshVertexPositions has failed.
	if ( Mesh==nullptr )
	{
		UE_LOGF(LogMeshBuilderModule, Warning, "NULL Mesh UObject passed to BuildMeshVertexPositions");
	}	
	else if (StaticMesh == nullptr)
	{
		UE_LOGF(LogMeshBuilderModule, Warning, "Mesh UObject %ls (%ls) passed to BuildMeshVertexPositions could not be converted to a UStaticMesh", *Mesh->GetFName().ToString(), *Mesh->GetPathName());
	}

	return false;
}

#if !WITH_ENGINE
static bool FailSkeletalMeshBuild()
{
	UE_LOGF(LogMeshBuilderModule, Error, "Cannot build skeletal meshes: a program without Engine doesn't have the skeletal mesh builder.");
	return false;
}
#endif

bool FMeshBuilderModule::BuildSkeletalMesh(FSkeletalMeshRenderData& OutRenderData, const FSkeletalMeshBuildParameters& SkeletalMeshBuildParameters)
{
#if WITH_ENGINE
	//Call the skeletal mesh builder
	return FSkeletalMeshBuilder().Build(OutRenderData, SkeletalMeshBuildParameters);
#else
	return FailSkeletalMeshBuild();
#endif
}

bool FMeshBuilderModule::BuildSkeletalMeshLODs(FSkeletalMeshRenderData& OutRenderData, USkeletalMesh* SkeletalMesh, const ITargetPlatform* TargetPlatform)
{
#if WITH_ENGINE
	return FSkeletalMeshBuilder().BuildLODs(OutRenderData, SkeletalMesh, TargetPlatform);
#else
	return FailSkeletalMeshBuild();
#endif
}
