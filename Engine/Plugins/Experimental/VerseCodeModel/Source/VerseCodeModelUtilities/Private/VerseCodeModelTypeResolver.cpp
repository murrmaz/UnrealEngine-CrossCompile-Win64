// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "VerseCodeModelTypeResolver.h"

#include "Api/VerseCodeModelText.h"
#include "Misc/Optional.h"
#include "Types/VerseCodeModelType.h"
#include "VerseCodeModel.h"

FVerseCodeModelTypeResolver::FVerseCodeModelTypeResolver(const FVerseCodeModel& InCodeModel, const UE::Core::FVersePath& InClassVersePath)
	: CodeModel(InCodeModel)
	, ClassVersePath(InClassVersePath)
{
}

UE::Core::FVersePath FVerseCodeModelTypeResolver::Resolve(const UE::Core::FVersePath& BuiltVersePath, const FString& TypeText)
{
	if (BuiltVersePath.IsValid() || TypeText.IsEmpty())
	{
		return BuiltVersePath;
	}
	if (const UE::Core::FVersePath* Known = Resolved.Find(TypeText))
	{
		return *Known;
	}

	const TOptional<FVerseCodeModelType> Type = CodeModel.Text().ParseType(TypeText, ClassVersePath);
	const bool bIsNamed = Type.IsSet() && Type->GetKind() == EVerseCodeModelTypeKind::Named;
	return Resolved.Add(TypeText, bIsNamed ? Type->GetVersePath() : UE::Core::FVersePath());
}
