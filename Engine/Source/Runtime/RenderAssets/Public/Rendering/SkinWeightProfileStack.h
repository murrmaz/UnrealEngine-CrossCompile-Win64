// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/StaticArray.h"
#include "Misc/StringBuilder.h"
#include "String/Join.h"
#include "Templates/TypeHash.h"
#include "UObject/NameTypes.h"

#define UE_API RENDERASSETS_API

/** An identifier to identify a skin weight profile layer stack.
  * Currently limited to two layers, but can be extended if needed.
  */
struct FSkinWeightProfileStack
{
	static constexpr int32 MaxLayerCount = 2;
	TStaticArray<FName, MaxLayerCount> Layers;

	FSkinWeightProfileStack() :
		Layers{InPlace, NAME_None}
	{}

	// A fancy way of specifying a function with FName argument count between 1 and MaxLayerCount
	template <
		typename... ArgTypes
		UE_REQUIRES((sizeof...(ArgTypes) > 0 && sizeof...(ArgTypes) <= MaxLayerCount) && UE::Core::Private::TCanBeConvertedToFromAll_V<FName, ArgTypes...>)
	>
	explicit FSkinWeightProfileStack(ArgTypes&&... Args)
		: Layers{Forward<ArgTypes>(Args)...}
	{
		// Make sure that we mark any remaining elements are NAME_None to avoid corrupted names.
		if constexpr (sizeof...(ArgTypes) < MaxLayerCount)
		{
			for (int32 LayerIndex = sizeof...(ArgTypes); LayerIndex < MaxLayerCount; ++LayerIndex)
			{
				Layers[LayerIndex] = NAME_None;
			}
		}
	}

	explicit FSkinWeightProfileStack(const FName InProfileNames[MaxLayerCount])
	{
		for (int32 LayerIndex = 0; LayerIndex < MaxLayerCount; ++LayerIndex)
		{
			Layers[LayerIndex] = InProfileNames[LayerIndex];
		}
	}

	bool operator==(const FSkinWeightProfileStack& InProfileStack) const
	{
		return Layers == InProfileStack.Layers;
	}

	bool operator!=(const FSkinWeightProfileStack& InProfileStack) const
	{
		return Layers != InProfileStack.Layers;
	}

	FName operator[](int32 InLayerIndex) const
	{
		return Layers[InLayerIndex];
	}

	FName& operator[](int32 InLayerIndex)
	{
		return Layers[InLayerIndex];
	}

	bool IsEmpty() const
	{
		for (int32 LayerIndex = 0; LayerIndex < MaxLayerCount; ++LayerIndex)
		{
			if (!Layers[LayerIndex].IsNone())
			{
				return false;
			}
		}
		return true;
	}

	void CopyIntoArray(FName OutProfileNames[MaxLayerCount]) const
	{
		for (int32 LayerIndex = 0; LayerIndex < MaxLayerCount; ++LayerIndex)
		{
			OutProfileNames[LayerIndex] = Layers[LayerIndex];
		}
	}

	/** Returns a normalized layer stack, such that any empty layers are collapsed. */
	FSkinWeightProfileStack Normalized() const
	{
		FSkinWeightProfileStack NormalizedLayers;

		for (int32 ReadLayer = 0, WriteLayer = 0; ReadLayer < MaxLayerCount; ++ReadLayer)
		{
			if (!Layers[ReadLayer].IsNone())
			{
				NormalizedLayers.Layers[WriteLayer++] = Layers[ReadLayer];
			}
		}
		return NormalizedLayers;
	}

	/** The names of all layers, for logs and resource names. Exported for the tests. */
	UE_API FString GetUniqueId() const;

	friend uint32 GetTypeHash(const FSkinWeightProfileStack& InProfileStack)
	{
		uint32 Hash = 0;
		for (int32 LayerIndex = 0; LayerIndex < MaxLayerCount; ++LayerIndex)
		{
			Hash = HashCombineFast(Hash, GetTypeHash(InProfileStack[LayerIndex]));
		}
		return Hash;
	}
};

#undef UE_API
