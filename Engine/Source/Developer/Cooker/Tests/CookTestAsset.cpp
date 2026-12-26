// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_LOW_LEVEL_TESTS

#include "CookTestAsset.h"

#include "Serialization/ArchiveUObjectFromStructuredArchive.h"
#include "UObject/Class.h"
#include "UObject/GarbageCollectionSchema.h"

IMPLEMENT_INTRINSIC_CLASS(UCookTestAsset, NO_API, UObject, COREUOBJECT_API, CookerTests,
	{
		UE::GC::DeclareIntrinsicMembers(Class, { UE_GC_MEMBER(UCookTestAsset, Reference) });
	}
);

IMPLEMENT_INTRINSIC_CLASS(UCookTestEditorOnlyObject, NO_API, UObject, COREUOBJECT_API, CookerTests, {});

IMPLEMENT_FSTRUCTUREDARCHIVE_SERIALIZER(UCookTestAsset)

void UCookTestAsset::Serialize(FArchive& Ar)
{
	Super::Serialize(Ar);
	Ar << Reference << Value;
}

#endif // WITH_LOW_LEVEL_TESTS
