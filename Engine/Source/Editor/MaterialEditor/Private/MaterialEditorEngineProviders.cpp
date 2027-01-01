// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// MaterialEditor-side implementation of the Engine editor-provider interface for material graphs.
// Bound by a self-registering static on MaterialEditor module load; Engine call sites are gated on
// GraphNode/MaterialGraph being non-null, objects only this module's graph code creates.

#include "Editor/IEditorMaterialGraphProvider.h"

#include "EdGraph/EdGraphPin.h"
#include "MaterialGraph/MaterialGraph.h"
#include "MaterialGraph/MaterialGraphNode.h"
#include "MaterialGraph/MaterialGraphNode_Comment.h"
#include "MaterialGraph/MaterialGraphNode_Composite.h"
#include "MaterialGraph/MaterialGraphSchema.h"
#include "Materials/Material.h"
#include "Materials/MaterialBuildData.h"
#include "Materials/MaterialFunction.h"
#include "Materials/MaterialFunctionBuildData.h"

namespace UE::Editor::Private
{

// ---------------------------------------------------------------------------
// MaterialGraph (UMaterialGraph / UMaterialGraphSchema / UMaterialGraphNode /
// _Comment / _Composite)
// ---------------------------------------------------------------------------
class FEditorMaterialGraphProviderImpl final : public IEditorMaterialGraphProvider
{
public:
	virtual void RefreshMaterialGraphNode(UEdGraphNode* GraphNode, bool bUpdatePreview) const override
	{
		const UMaterialGraphSchema* Schema = CastChecked<const UMaterialGraphSchema>(GraphNode->GetSchema());

		if (bUpdatePreview)
		{
			// Make sure that all other nodes also require a preview update.
			if (UMaterialGraphNode* Node = Cast<UMaterialGraphNode>(GraphNode))
			{
				Node->PropagatePropertyChange();
			}

			// Update the expression preview and the material to reflect the change
			GetDefault<UMaterialGraphSchema>()->ForceVisualizationCacheClear();

			Schema->UpdateMaterialOnDefaultValueChanged(GraphNode->GetGraph());
			// There might be other properties affected by this property change (e.g. propertyA determines if propertyB is read-only) so refresh the detail view
			Schema->UpdateDetailView(GraphNode->GetGraph());
		}
		else
		{
			Schema->MarkMaterialDirty(GraphNode->GetGraph());
		}
	}

	virtual void RecreateAndLinkMaterialGraphNode(UEdGraphNode* GraphNode) const override
	{
		CastChecked<UMaterialGraphNode>(GraphNode)->RecreateAndLinkNode();
	}

	virtual void SetMaterialCommentNodeColor(UEdGraphNode* GraphNode, const FLinearColor& InColor) const override
	{
		CastChecked<UMaterialGraphNode_Comment>(GraphNode)->CommentColor = InColor;
	}

	virtual void SetMaterialCommentNodeFontSize(UEdGraphNode* GraphNode, int32 InFontSize) const override
	{
		CastChecked<UMaterialGraphNode_Comment>(GraphNode)->FontSize = InFontSize;
	}

	virtual void SetMaterialCommentNodeColorBubble(UEdGraphNode* GraphNode, bool bInColorBubble) const override
	{
		CastChecked<UMaterialGraphNode_Comment>(GraphNode)->bColorCommentBubble = bInColorBubble;
	}

	virtual void SetMaterialCommentNodeBubbleVisible(UEdGraphNode* GraphNode, bool bInVisible) const override
	{
		UMaterialGraphNode_Comment* CommentNode = CastChecked<UMaterialGraphNode_Comment>(GraphNode);
		CommentNode->bCommentBubbleVisible_InDetailsPanel = bInVisible;
		CommentNode->bCommentBubbleVisible = bInVisible;
		CommentNode->bCommentBubblePinned = bInVisible;
	}

	virtual void SetMaterialCommentNodeGroupMode(UEdGraphNode* GraphNode, bool bInGroupMode) const override
	{
		CastChecked<UMaterialGraphNode_Comment>(GraphNode)->MoveMode = bInGroupMode ? ECommentBoxMode::GroupMovement : ECommentBoxMode::NoGroupMovement;
	}

	virtual void SetMaterialCommentNodeLocked(UEdGraphNode* GraphNode, bool bInLocked) const override
	{
		CastChecked<UMaterialGraphNode_Comment>(GraphNode)->bLocked = bInLocked;
	}

	virtual void RenameMaterialCompositeBoundGraph(UEdGraphNode* GraphNode, const FString& NewName) const override
	{
		if (UMaterialGraphNode_Composite* CompositeNode = Cast<UMaterialGraphNode_Composite>(GraphNode))
		{
			if (CompositeNode->BoundGraph && CompositeNode->BoundGraph->GetName() != NewName)
			{
				CompositeNode->BoundGraph->Rename(*NewName);
			}
		}
	}

	virtual void RelinkMaterialGraphForMaterial(UMaterial* Material) const override
	{
		UMaterialGraph* MaterialGraph = Material->GetPartial<FMaterialGraphData>().MaterialGraph;
		MaterialGraph->Modify();
		MaterialGraph->LinkGraphNodesFromMaterial();
		MaterialGraph->LinkMaterialExpressionsFromGraph();
	}

	virtual void ModifyMaterialGraph(UMaterial* Material) const override
	{
		if (UMaterialGraph* MaterialGraph = Material->GetPartial<FMaterialGraphData>().MaterialGraph)
		{
			MaterialGraph->Modify();
		}
	}

	virtual void RebuildMaterialGraph(UMaterial* Material) const override
	{
		if (UMaterialGraph* MaterialGraph = Material->GetPartial<FMaterialGraphData>().MaterialGraph)
		{
			MaterialGraph->RebuildGraph();
		}
	}

	virtual void MarkMaterialGraphPackageDirty(UMaterial* Material) const override
	{
		if (UMaterialGraph* MaterialGraph = Material->GetPartial<FMaterialGraphData>().MaterialGraph)
		{
			MaterialGraph->MarkPackageDirty();
		}
	}

	virtual void NotifyMaterialFunctionGraphChanged(UMaterialFunction* MaterialFunction) const override
	{
		if (UMaterialGraph* MaterialGraph = MaterialFunction->GetPartial<FMaterialFunctionBuildData>().MaterialGraph)
		{
			MaterialGraph->NotifyGraphChanged();
		}
	}
};

static FEditorMaterialGraphProviderImpl GMaterialGraphProviderImpl;
static struct FEditorMaterialGraphProviderRegistrar
{
	FEditorMaterialGraphProviderRegistrar() { ::GEditorMaterialGraphProvider = &GMaterialGraphProviderImpl; }
	~FEditorMaterialGraphProviderRegistrar() { ::GEditorMaterialGraphProvider = nullptr; }
} GMaterialGraphProviderRegistrar_Instance;

} // namespace UE::Editor::Private
