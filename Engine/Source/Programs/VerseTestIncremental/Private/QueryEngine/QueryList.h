// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Misc/AssertionMacros.h"

// Elements linked through their Next member, in the order they were added. An element is in one list at a time.
template <typename ElementType>
struct TQueryList
{
	bool IsEmpty() const
	{
		return Head == nullptr;
	}

	void Add(ElementType& Element)
	{
		Element.Next = nullptr;
		if (Tail != nullptr)
		{
			Tail->Next = &Element;
		}
		else
		{
			Head = &Element;
		}
		Tail = &Element;
	}

	void AddFirst(ElementType& Element)
	{
		Element.Next = Head;
		Head = &Element;
		if (Tail == nullptr)
		{
			Tail = &Element;
		}
	}

	// Moves the elements of Other to the front, in their order
	void Prepend(TQueryList&& Other)
	{
		if (Other.Head == nullptr)
		{
			return;
		}

		Other.Tail->Next = Head;
		Head = Other.Head;
		if (Tail == nullptr)
		{
			Tail = Other.Tail;
		}

		Other.Head = nullptr;
		Other.Tail = nullptr;
	}

	// Moves the elements of Other to the end, in their order
	void Append(TQueryList&& Other)
	{
		if (Other.Head == nullptr)
		{
			return;
		}

		if (Tail != nullptr)
		{
			Tail->Next = Other.Head;
		}
		else
		{
			Head = Other.Head;
		}
		Tail = Other.Tail;

		Other.Head = nullptr;
		Other.Tail = nullptr;
	}

	ElementType& RemoveFirst()
	{
		check(Head != nullptr);

		ElementType& Element = *Head;
		Head = Element.Next;
		if (Head == nullptr)
		{
			Tail = nullptr;
		}
		Element.Next = nullptr;
		return Element;
	}

	ElementType* Head = nullptr;
	ElementType* Tail = nullptr;
};
