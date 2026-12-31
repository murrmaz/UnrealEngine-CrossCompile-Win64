// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/StringView.h"
#include "CoreTypes.h"
#include "Online/Trace/TraceLiteral.h"

namespace UE::Online::Trace
{

/**
 * The name of a span or of an event: a plain string literal of printable ASCII, so every process exports it with
 * the same text. Never build one from per-player or per-request text.
 */
class FSpanName
{
public:
	template <int32 NameSize>
	consteval FSpanName(const ANSICHAR (&InLiteral)[NameSize])
		: Literal(InLiteral, NameSize - 1)
	{
		Private::CheckTraceLiteral(InLiteral, NameSize - 1);
	}

	constexpr FAnsiStringView GetLiteral() const
	{
		return Literal;
	}

private:
	FAnsiStringView Literal;
};

/**
 * A span's error code: a plain string literal of printable ASCII, such as "http.no_response". Map a layer's result to
 * one of a fixed set; never pass its message or a server's code, whose values have no bound and may carry player data.
 */
class FTraceErrorCode
{
public:
	template <int32 CodeSize>
	consteval FTraceErrorCode(const ANSICHAR (&InLiteral)[CodeSize])
		: Literal(InLiteral, CodeSize - 1)
	{
		Private::CheckTraceLiteral(InLiteral, CodeSize - 1);
	}

	constexpr FAnsiStringView GetLiteral() const
	{
		return Literal;
	}

private:
	FAnsiStringView Literal;
};

} // UE::Online::Trace
