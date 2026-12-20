// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Map.h"
#include "Containers/UnrealString.h"
#include "Containers/VersePath.h"
#include "Internationalization/LocKeyFuncs.h"

#define UE_API VERSECODEMODELUTILITIES_API

class FVerseCodeModel;

/**
 * Finds the type a name spells in the bodies of one class, where the node holding the name carries no path. A build
 * resolves the names of a body, and a body read from text, as after an edit or an undo, has had no build.
 * The resolver must not outlive the code model.
 */
class FVerseCodeModelTypeResolver
{
public:
	UE_API FVerseCodeModelTypeResolver(const FVerseCodeModel& InCodeModel, const UE::Core::FVersePath& InClassVersePath);

	/**
	 * @param BuiltVersePath	The path the node carries, unset where the build gave none.
	 * @param TypeText			The type as the node spells it.
	 * @return BuiltVersePath where it is set. Otherwise the definition TypeText names as
	 *         FVerseCodeModelText::ParseType reads it in the class, or an unset path when it names none.
	 */
	UE_API UE::Core::FVersePath Resolve(const UE::Core::FVersePath& BuiltVersePath, const FString& TypeText);

	const FVerseCodeModel& GetCodeModel() const { return CodeModel; }

	const UE::Core::FVersePath& GetClassVersePath() const { return ClassVersePath; }

private:
	const FVerseCodeModel& CodeModel;

	UE::Core::FVersePath ClassVersePath;

	/** What each spelled type resolved to, an unset path for one that names no type. Verse spells `Color` and `color` as two types. */
	TMap<FString, UE::Core::FVersePath, FDefaultSetAllocator, FLocKeyMapFuncs<UE::Core::FVersePath>> Resolved;
};

#undef UE_API
