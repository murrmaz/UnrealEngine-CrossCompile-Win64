// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MaterialCache/MaterialCacheAttribute.h"

#include "UObject/Class.h"
#include "UObject/PropertyTag.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(MaterialCacheAttribute)

bool FMaterialCacheAttributeDecl::SerializeFromMismatchedTag(const FPropertyTag& Tag, FStructuredArchive::FSlot Slot)
{
	const bool bTaggedEnum = Tag.Type == NAME_EnumProperty || (Tag.Type == NAME_ByteProperty && Tag.GetType().GetParameterCount() > 0);
	if (!bTaggedEnum)
	{
		return false;
	}

	FName ValueName;
	Slot << ValueName;

	const int64 Value = StaticEnum<EMaterialCacheAttribute>()->GetValueByName(ValueName);
	if (Value == INDEX_NONE)
	{
		return false;
	}

	Attribute = static_cast<EMaterialCacheAttribute>(Value);
	Name = NAME_None;
	return true;
}
