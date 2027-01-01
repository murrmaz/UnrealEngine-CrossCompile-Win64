// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/MaterialExpressionInputLoop.h"

#if WITH_EDITOR
#include "MaterialExpressionIO.h"
#include "Materials/MaterialExpression.h"
#include "Materials/MaterialExpressionMaterialAttributeLayers.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"

namespace UE::Materials
{

/** The expressions on the path from the first expression to the one being visited, as a linked list on the stack. */
struct FInputLoopExpressionStack
{
	const UMaterialExpression* Expression;
	const FInputLoopExpressionStack* Previous;

	bool Contains(const UMaterialExpression* OtherExpression) const
	{
		const FInputLoopExpressionStack* Node = this;
		while (Node->Expression)
		{
			if (Node->Expression == OtherExpression)
			{
				return true;
			}
			Node = Node->Previous;
		}
		return false;
	}
};

/** Whether Expression calls into a material function or a layer stack, whose inputs are strongly typed. */
static bool IsMaterialFunctionBoundary(const UMaterialExpression& Expression)
{
	return Expression.IsA<UMaterialExpressionMaterialFunctionCall>() || Expression.IsA<UMaterialExpressionMaterialAttributeLayers>();
}

static bool ContainsInputLoopInternal(UMaterialExpression& Expression, const FInputLoopExpressionStack& ExpressionStack, TSet<UMaterialExpression*>& VisitedExpressions, bool bStopOnFunctionCall)
{
	for (FExpressionInputIterator It{ &Expression }; It; ++It)
	{
		UMaterialExpression* InputExpression = It->Expression;
		if (!InputExpression)
		{
			continue;
		}

		// ContainsInputLoop primarily used to detect safe traversal path for IsResultMaterialAttributes.
		// In those cases we can bail on a function as the inputs are strongly typed
		if (bStopOnFunctionCall && IsMaterialFunctionBoundary(*InputExpression))
		{
			continue;
		}

		// A cycle is detected if one of this node's inputs leads back to a node we're coming from.
		if (ExpressionStack.Contains(InputExpression))
		{
			return true;
		}

		// Add this expression to the visited set. If it was already there, we do not need to explore it again.
		bool bAlreadyVisited = false;
		VisitedExpressions.Add(InputExpression, &bAlreadyVisited);
		if (bAlreadyVisited)
		{
			continue;
		}

		// Push this expression onto the stack and carry on crawling through this expression.
		const FInputLoopExpressionStack ExpressionStackWithThisInput{ InputExpression, &ExpressionStack };
		if (ContainsInputLoopInternal(*InputExpression, ExpressionStackWithThisInput, VisitedExpressions, bStopOnFunctionCall))
		{
			return true;
		}
	}

	return false;
}

bool ContainsInputLoop(UMaterialExpression& Expression, bool bStopOnFunctionCall)
{
	TSet<UMaterialExpression*> VisitedExpressions;
	return ContainsInputLoopInternal(Expression, FInputLoopExpressionStack{ nullptr, nullptr }, VisitedExpressions, bStopOnFunctionCall);
}

bool ContainsInputLoop(UMaterialExpression& Expression, TSet<UMaterialExpression*>& VisitedExpressions, bool bStopOnFunctionCall)
{
	if (VisitedExpressions.Contains(&Expression))
	{
		return false;
	}
	return ContainsInputLoopInternal(Expression, FInputLoopExpressionStack{ nullptr, nullptr }, VisitedExpressions, bStopOnFunctionCall);
}

} // namespace UE::Materials

#endif // WITH_EDITOR
