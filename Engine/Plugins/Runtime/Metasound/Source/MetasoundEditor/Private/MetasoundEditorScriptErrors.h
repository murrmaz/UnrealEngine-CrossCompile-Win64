// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "AudioEditorScriptingUtils.h"
#include "Containers/UnrealString.h"
#include "Templates/ValueOrError.h"

class UObject;

namespace UE::Audio::MetaSoundEditorScripting
{
	inline TValueOrError<void, FString> CheckReadAccess(const UObject& Asset)
	{
		if (!EditorScripting::CanReadAsset(&Asset))
		{
			return MakeError(FString::Printf(TEXT("'%s' is not accessible"), *EditorScripting::ToDisplayPath(&Asset)));
		}
		return MakeValue();
	}

	inline TValueOrError<void, FString> CheckWriteAccess(const UObject& Asset)
	{
		TValueOrError<void, FString> ReadAccess = CheckReadAccess(Asset);
		if (ReadAccess.HasError())
		{
			return ReadAccess;
		}
		if (!EditorScripting::CanWriteAsset(&Asset))
		{
			return MakeError(FString::Printf(TEXT("'%s' is read-only"), *EditorScripting::ToDisplayPath(&Asset)));
		}
		return MakeValue();
	}

	template <typename ValueType>
	ValueType ValueOrRaise(const TCHAR* FunctionName, TValueOrError<ValueType, FString>&& Result)
	{
		if (Result.HasError())
		{
			EditorScripting::RaiseError(FunctionName, Result.GetError());
			return ValueType();
		}
		return Result.StealValue();
	}

	inline void ValueOrRaise(const TCHAR* FunctionName, TValueOrError<void, FString>&& Result)
	{
		if (Result.HasError())
		{
			EditorScripting::RaiseError(FunctionName, Result.GetError());
		}
	}
}
