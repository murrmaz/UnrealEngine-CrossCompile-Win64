// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Animation/ReferenceSkeletonModifier.h"
#include "ReferenceSkeleton.h"

#include "DataflowSkeleton.generated.h"

#define UE_API DATAFLOWENGINE_API

namespace UE::Geometry
{
	class FDynamicMesh3;
}

/** 
* Represents skeletons for dataflow
*/
USTRUCT()
struct FDataflowSkeleton
{
	GENERATED_USTRUCT_BODY()

	// read-only access to the underlying skeleton object
	UE_API const FReferenceSkeleton& GetRefSkeleton() const;

	UE_API FReferenceSkeletonModifier ModifySkeleton();

	UE_API void Empty();
	
	UE_API void Copy(const FReferenceSkeleton& ToCopy);

	UE_API bool Serialize(FArchive& Ar);

private:
	FReferenceSkeleton RefSkeleton;
};

template<> struct TStructOpsTypeTraits<FDataflowSkeleton> : public TStructOpsTypeTraitsBase2<FDataflowSkeleton>
{
	enum
	{
		WithSerializer = true,
	};
};

#undef UE_API
