// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Algo/StableSort.h"
#include "Containers/ArrayView.h"
#include "DataStorage/RowHandle.h"
#include "HAL/Platform.h"
#include "Misc/AssertionMacros.h"
#include "Misc/MemStack.h"
#include "Templates/Invoke.h"
#include "Templates/Sorting.h"

namespace UE::Editor::DataStorage
{
	/**
	 * The number of items from which SortByRow uses a radix sort instead of a stable comparison sort, from
	 * TEDS.Feature.RowSort.RadixSortThreshold.
	 */
	TYPEDELEMENTFRAMEWORK_API int32 GetRowSortRadixThreshold();

	/**
	 * Sorts Items from the lowest to the highest row that Projection returns for each. The sort is stable. From GetRowSortRadixThreshold()
	 * items on it's a radix sort that uses Buffer as uninitialized storage, so Buffer has to hold at least as many elements as Items.
	 * Below that it's a comparison sort that leaves Buffer untouched.
	 */
	template<typename T, typename TProjection>
	void SortByRow(TArrayView<T> Items, TArrayView<T> Buffer, TProjection Projection);

	/** Sorts like the overload with a buffer, but takes the buffer from the mem stack, so the caller keeps an FMemMark open. */
	template<typename T, typename TProjection>
	void SortByRow(TArrayView<T> Items, TProjection Projection);
} // namespace UE::Editor::DataStorage

// Implementations

namespace UE::Editor::DataStorage
{
	namespace Private
	{
		template<typename T, typename TProjection>
		void RadixSortByRow(TArrayView<T> Items, T* Buffer, TProjection& Projection)
		{
			// The radix sort constructs moved values in Buffer without destroying them.
			static_assert(std::is_trivially_destructible_v<T>, "SortByRow only sorts trivially destructible values.");
			RadixSort64<ERadixSortBufferState::IsUninitialized>(Items.GetData(), Buffer, Items.Num(),
				[&Projection](const T& Item)
				{
					return Invoke(Projection, Item).AsNumber();
				});
		}

		template<typename T, typename TProjection>
		void StableSortByRow(TArrayView<T> Items, TProjection& Projection)
		{
			Algo::StableSortBy(Items, [&Projection](const T& Item)
				{
					return Invoke(Projection, Item).AsNumber();
				});
		}
	}

	template<typename T, typename TProjection>
	void SortByRow(TArrayView<T> Items, TArrayView<T> Buffer, TProjection Projection)
	{
		if (Items.Num() >= GetRowSortRadixThreshold())
		{
			checkf(Buffer.Num() >= Items.Num(), TEXT("The buffer for sorting by row needs to hold at least %i elements."), Items.Num());
			Private::RadixSortByRow(Items, Buffer.GetData(), Projection);
		}
		else
		{
			Private::StableSortByRow(Items, Projection);
		}
	}

	template<typename T, typename TProjection>
	void SortByRow(TArrayView<T> Items, TProjection Projection)
	{
		if (Items.Num() >= GetRowSortRadixThreshold())
		{
			Private::RadixSortByRow(Items, New<T>(FMemStack::Get(), Items.Num(), alignof(T)), Projection);
		}
		else
		{
			Private::StableSortByRow(Items, Projection);
		}
	}
} // namespace UE::Editor::DataStorage
