// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "UObject/Object.h"
#include "UObject/ObjectPtr.h"

/** Asset the cook tests save and cook: a value to change, and a hard reference that makes it depend on another asset. */
class UCookTestAsset : public UObject
{
	DECLARE_CLASS_INTRINSIC(UCookTestAsset, UObject, CLASS_None, TEXT("/Script/CookerTests"))

public:
	virtual void Serialize(FArchive& Ar) override;
	DECLARE_FSTRUCTUREDARCHIVE_SERIALIZER(UCookTestAsset, NO_API)

	TObjectPtr<UObject> Reference;
	int32 Value = 0;
};

/** Object only the editor needs: a cook for a platform without editor objects leaves it out of the package. */
class UCookTestEditorOnlyObject : public UObject
{
	DECLARE_CLASS_INTRINSIC(UCookTestEditorOnlyObject, UObject, CLASS_None, TEXT("/Script/CookerTests"))

public:
	virtual bool IsEditorOnly() const override { return true; }
};
