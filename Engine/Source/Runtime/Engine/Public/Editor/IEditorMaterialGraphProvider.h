// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "HAL/Platform.h"
#include "Containers/UnrealString.h"

#if WITH_EDITOR

class UEdGraphNode;
class UMaterial;
class UMaterialFunction;
struct FLinearColor;

/**
 * Editor-side material-graph operations callable from the runtime Engine module
 * (used by UMaterialExpression / UMaterialFunction edit-time code).
 */
class IEditorMaterialGraphProvider
{
public:
	virtual ~IEditorMaterialGraphProvider() = default;

	/** FMaterialExpressionEditorFunctions::RefreshNode body: propagate change / clear visualization cache / update material+detail view (or mark dirty). */
	virtual void RefreshMaterialGraphNode(UEdGraphNode* GraphNode, bool bUpdatePreview) const = 0;

	/** CastChecked<UMaterialGraphNode>(GraphNode)->RecreateAndLinkNode(). */
	virtual void RecreateAndLinkMaterialGraphNode(UEdGraphNode* GraphNode) const = 0;

	/** Sets UMaterialGraphNode_Comment::CommentColor. */
	virtual void SetMaterialCommentNodeColor(UEdGraphNode* GraphNode, const FLinearColor& InColor) const = 0;

	/** Sets UMaterialGraphNode_Comment::FontSize. */
	virtual void SetMaterialCommentNodeFontSize(UEdGraphNode* GraphNode, int32 InFontSize) const = 0;

	/** Sets UMaterialGraphNode_Comment::bColorCommentBubble. */
	virtual void SetMaterialCommentNodeColorBubble(UEdGraphNode* GraphNode, bool bInColorBubble) const = 0;

	/** Sets UMaterialGraphNode_Comment bubble-visible/pinned trio from a single flag. */
	virtual void SetMaterialCommentNodeBubbleVisible(UEdGraphNode* GraphNode, bool bInVisible) const = 0;

	/** Sets UMaterialGraphNode_Comment::MoveMode to GroupMovement (true) or NoGroupMovement (false). */
	virtual void SetMaterialCommentNodeGroupMode(UEdGraphNode* GraphNode, bool bInGroupMode) const = 0;

	/** Sets UMaterialGraphNode_Comment::bLocked. */
	virtual void SetMaterialCommentNodeLocked(UEdGraphNode* GraphNode, bool bInLocked) const = 0;

	/** Renames a UMaterialGraphNode_Composite::BoundGraph to NewName if it differs (no-op for non-composite nodes). */
	virtual void RenameMaterialCompositeBoundGraph(UEdGraphNode* GraphNode, const FString& NewName) const = 0;

	/** Material->MaterialGraph->Modify/LinkGraphNodesFromMaterial/LinkMaterialExpressionsFromGraph. */
	virtual void RelinkMaterialGraphForMaterial(UMaterial* Material) const = 0;

	/** Material->MaterialGraph->Modify() (no-op if the material has no graph). */
	virtual void ModifyMaterialGraph(UMaterial* Material) const = 0;

	/** Material->MaterialGraph->RebuildGraph() (no-op if the material has no graph). */
	virtual void RebuildMaterialGraph(UMaterial* Material) const = 0;

	/** Material->MaterialGraph->MarkPackageDirty() (no-op if the material has no graph). */
	virtual void MarkMaterialGraphPackageDirty(UMaterial* Material) const = 0;

	/** UMaterialFunction::MaterialGraph->NotifyGraphChanged(). */
	virtual void NotifyMaterialFunctionGraphChanged(UMaterialFunction* MaterialFunction) const = 0;
};

extern ENGINE_API IEditorMaterialGraphProvider* GEditorMaterialGraphProvider;

#endif // WITH_EDITOR
