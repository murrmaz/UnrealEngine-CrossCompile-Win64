// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#if WITH_EDITOR

#include "Materials/Translation/MaterialGraph.h"

// Compatibility mode support of FMaterialGraph for graphs the legacy translator accepts: loops broken by building
// expressions per requested output, MaterialAttributes values read as primitives by building expressions per
// attribute, and stale input masks. The splits build expressions under keys only their consumer knows, and restart
// the traversal when they do.
namespace MaterialTranslation::Private
{
	// Switches the expressions on the cycle to one build per requested output. False when the loop is real.
	bool TryBreakLoop(FMaterialGraph& Graph, int32 CycleTargetBuild);

	// Discards the in-flight builds after a split, keeping everything already built.
	void RestartTraversal(FMaterialGraph& Graph);

	// Whether some producers are built per output or per attribute slice.
	bool HasSplitExpressions(const FMaterialGraph& Graph);

	// Sets the variant and requested output Key builds an expression split per output or per attribute in, for a request of
	// OutputIndex in Variant, by an attribute pin if AttributePinIndex is set.
	void SetSplitKey(FMaterialGraph& Graph, FMaterialGraph::FExpressionKey& Key, int32 OutputIndex, uint64 Variant, int32 AttributePinIndex);

	// The expression input reading a value: its expression and the index of the input, INDEX_NONE to look it up.
	struct FInputReader
	{
		UMaterialExpression* Expression = nullptr;
		int32 InputIndex = INDEX_NONE;
	};

	// Reads Value, built for Output by Producer, like legacy: applies a stale input mask, then
	// ReadMaterialAttributesInPrimitiveSocket for the expression being built unless bWhole.
	TOptional<MIR::FValue*> ReadBuiltValue(FMaterialGraph& Graph, const FExpressionInput* Input, const FExpressionOutput* Output, FMaterialGraph::FExpressionBuild& Producer, MIR::FValue* Value, int32 AttributePinIndex, bool bWhole);

	// Reads Value, flowing into Input of Reader, as the attribute being built when it is a MaterialAttributes value read
	// as a primitive. Unset when the traversal restarts to split per attribute.
	TOptional<MIR::FValue*> ReadMaterialAttributesInPrimitiveSocket(FMaterialGraph& Graph, const FExpressionInput* Input, MIR::FValue* Value, FInputReader Reader, int32 AttributePinIndex);
} // namespace MaterialTranslation::Private

#endif // WITH_EDITOR
