// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "UObject/PerPlatformProperties.h"

#include "SkeletalMeshVertexAttribute.generated.h"

#define UE_API RENDERASSETS_API

// Skeletal meshes store these in their LOD settings. ScriptPackage=Engine keeps the script paths they were saved with.

UENUM(ScriptPackage=Engine)
enum class ESkeletalMeshVertexAttributeDataType
{
	Float UMETA(DisplayName="Float", ToolTip="Store the vertex attribute values as a 32-bit floating point (float)"),
	HalfFloat UMETA(DisplayName="Half-float", ToolTip="Store the vertex attribute values as a 16-bit floating point (half)"),
	NUInt8 UMETA(DisplayName="8-bit Unsigned Normalized", ToolTip="Quantize and store the vertex attribute values as an unsigned normalized 8-bit integer. Values outside the [0.0 - 1.0] range are clamped."),
	// Commented out until we have PixelFormat support for these types.
	// NSInt8 UMETA(DisplayName="8-bit Signed Normalized", ToolTip="Quantize and store the vertex attribute values as a signed normalized 8-bit integer. Values outside the [-1.0 - 1.0] range are clamped."),
	// NUInt16 UMETA(DisplayName="16-bit Unsigned Normalized", ToolTip="Quantize and store the vertex attribute values as an unsigned normalized 16-bit integer. Values outside the [0.0 - 1.0] range are clamped."),
	// NSInt16 UMETA(DisplayName="16-bit Signed Normalized", ToolTip="Quantize and store the vertex attribute values as a signed normalized 16-bit integer. Values outside the [-1.0 - 1.0] range are clamped.")
};


/** A structure to store user-controllable settings for attributes */  
USTRUCT(ScriptPackage=Engine)
struct FSkeletalMeshVertexAttributeInfo
{
	GENERATED_BODY()

	/** Whether this vertex attribute should be included in the render data. Requires a rebuild of the render mesh. */
	UPROPERTY(EditAnywhere, Category="Vertex Attributes")
	FPerPlatformBool EnabledForRender = false;
	
	/** The name of the vertex attribute */
	UPROPERTY(VisibleAnywhere, Category="Vertex Attributes")
	FName Name;

	/** The data type to store the vertex data as for rendering */
	UPROPERTY(EditAnywhere, Category="Vertex Attributes")
	ESkeletalMeshVertexAttributeDataType DataType = ESkeletalMeshVertexAttributeDataType::Float;

	/** Returns true if this attribute is enabled for rendering on this platform */
	UE_API bool IsEnabledForRender() const;
};

#undef UE_API
