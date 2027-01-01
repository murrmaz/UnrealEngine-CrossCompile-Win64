// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Animation/BoneReference.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(BoneReference)

// need this because of BoneReference being used in CurveMetaData and that is in SmartName
FArchive& operator<<(FArchive& Ar, FBoneReference& B)
{
	Ar << B.BoneName;
	return Ar;
}
