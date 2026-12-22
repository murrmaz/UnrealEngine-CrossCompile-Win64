// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ToolsetRegistry/ObjectAccess.h"

#include "UObject/GarbageCollection.h"
#include "UObject/UObjectGlobals.h"

#if WITH_EDITOR
#include "Interfaces/Interface_AsyncCompilation.h"
#include "Templates/Casts.h"
#endif

namespace UE::ToolsetRegistry
{
	FString MakeUnsafeReadError(FStringView InSubject, FStringView InAction)
	{
		if (IsGarbageCollectingAndLockingUObjectHashTables())
		{
			return FString::Printf(TEXT("%.*s cannot be %.*s while garbage collection is running; retry when it finishes"),
				InSubject.Len(), InSubject.GetData(), InAction.Len(), InAction.GetData());
		}
		return FString::Printf(TEXT("%.*s cannot be %.*s while a package is saving; retry when the save finishes"),
			InSubject.Len(), InSubject.GetData(), InAction.Len(), InAction.GetData());
	}

	bool IsCompilingWhileFindsAreUnsafe(const UObject* InObject)
	{
#if WITH_EDITOR
		if (InObject == nullptr || UE::IsFindObjectAllowed())
		{
			return false;
		}
		const IInterface_AsyncCompilation* Compilable = Cast<IInterface_AsyncCompilation>(InObject);
		return Compilable != nullptr && Compilable->IsCompiling();
#else
		return false;
#endif
	}
}
