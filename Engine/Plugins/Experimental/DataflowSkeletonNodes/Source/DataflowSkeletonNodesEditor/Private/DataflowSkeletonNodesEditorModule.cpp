// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "EditMeshSkeletonDataflowNode.h"
#include "EditSkeletonDataflowNode.h"
#include "EditMeshSkeletonTool.h"

#include "Dataflow/DataflowToolRegistry.h"
#include "Framework/Commands/UICommandList.h"
#include "Modules/ModuleInterface.h"
#include "Modules/ModuleManager.h"
#include "Styling/AppStyle.h"
#include "Textures/SlateIcon.h"
#include "UObject/UObjectGlobals.h"

#define LOCTEXT_NAMESPACE "DataflowSkeletonNodesEditor"

namespace UE::Dataflow::Skeleton::Private
{
	/** The tool has no hotkey of its own, so there is nothing to swap in and out */
	class FToolActionCommands : public UE::Dataflow::FDataflowToolRegistry::IDataflowToolActionCommands
	{
	public:
		virtual void UnbindActiveCommands(const TSharedPtr<FUICommandList>& UICommandList) const override
		{
		}

		virtual void BindCommandsForCurrentTool(const TSharedPtr<FUICommandList>& UICommandList, UInteractiveTool* Tool) const override
		{
		}
	};
}

class FDataflowSkeletonNodesEditorModule : public IModuleInterface
{
public:
	virtual void StartupModule() override
	{
		using namespace UE::Dataflow;

		// the same tool edits both nodes, the toolbar button wires the new node onto an upstream output of the matching type
		FDataflowToolRegistry::Get().AddNodeToToolMapping(FDataflowEditMeshSkeletonNode::StaticType(),
			NewObject<UDataflowEditMeshSkeletonToolBuilder>(),
			MakeShared<Skeleton::Private::FToolActionCommands>(),
			FSlateIcon(FAppStyle::GetAppStyleSetName(), "SkeletonTree.Bone"),
			LOCTEXT("AddEditMeshSkeletonNodeButtonText", "Edit Mesh Skeleton"),
			FName("General"),
			FName("TObjectPtr<UDataflowMesh>"),
			FName("Mesh"));

		FDataflowToolRegistry::Get().AddNodeToToolMapping(FDataflowEditSkeletonNode::StaticType(),
			NewObject<UDataflowEditMeshSkeletonToolBuilder>(),
			MakeShared<Skeleton::Private::FToolActionCommands>(),
			FSlateIcon(FAppStyle::GetAppStyleSetName(), "SkeletonTree.Bone"),
			LOCTEXT("AddEditSkeletonNodeButtonText", "Edit Skeleton"),
			FName("General"),
			FName("FDataflowSkeleton"),
			FName("Skeleton"));
	}

	virtual void ShutdownModule() override
	{
		if (!UObjectInitialized())
		{
			return;
		}
		UE::Dataflow::FDataflowToolRegistry::Get().RemoveNodeToToolMapping(FDataflowEditMeshSkeletonNode::StaticType());
		UE::Dataflow::FDataflowToolRegistry::Get().RemoveNodeToToolMapping(FDataflowEditSkeletonNode::StaticType());
	}
};

IMPLEMENT_MODULE(FDataflowSkeletonNodesEditorModule, DataflowSkeletonNodesEditor)

#undef LOCTEXT_NAMESPACE
