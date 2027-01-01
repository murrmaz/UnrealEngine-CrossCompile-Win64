// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "PixelFormat.h"
#include "VirtualTexturingFwd.h"
#include "Containers/Array.h"
#include "Containers/Set.h"
#include "Serialization/StructuredArchive.h"
#include "UObject/NameTypes.h"
#include "MaterialCacheAttribute.generated.h"

struct FPropertyTag;

/** Max number of runtime layers (i.e., render targets and VT layers) */
inline constexpr uint32 MaterialCacheMaxRuntimeLayers    = VIRTUALTEXTURE_SPACE_MAXLAYERS;

/** Max number of written tags for a given primitive */
inline constexpr uint32 MaterialCacheMaxTagsPerPrimitive = 4u;

/** Debug toggles */
inline constexpr bool MaterialCacheDebugUseIdentities = true;

/** Attributes which each material cache texture may store */
UENUM(BlueprintType, ScriptPackage=Engine)
enum class EMaterialCacheAttribute : uint8
{
	/**
	 * General material attributes
	 * Always prefer these over generic formats due to packing and compression constraints
	 **/
	BaseColor,
	Normal,
	Roughness,
	Specular,
	Metallic,
	Opacity,
	WorldPosition,

	/** Displacement, [0-1] normalized */
	Displacement,

	/** World height */
	/** TODO[MP]: Store local to the primitives bounds */
	WorldHeight,

	/** Signed distance to the cached surface, estimated at a given query and sample position */
	SurfaceDistance,

	/** Generic 8-bit mask */
	Mask,

	/** Generic 32-bit float */
	Float
};

/** Attribute identities, effectively known packing schemes */
UENUM(BlueprintType, ScriptPackage=Engine)
enum class EMaterialCacheAttributeIdentity : uint8
{
	None,
	BaseColorRoughness,
	NormalSpecularOpacity,
	MetallicWorldPositionOffset,
	SpecularRoughnessMetallicOpacity,
	RoughnessMetallic,
	Displacement
};

USTRUCT(BlueprintType, ScriptPackage=Engine)
struct FMaterialCacheAttributeDecl
{
	GENERATED_BODY()

	FMaterialCacheAttributeDecl() = default;

	FMaterialCacheAttributeDecl(EMaterialCacheAttribute InAttribute, FName InName = NAME_None)
		: Attribute(InAttribute)
		, Name(InName)
	{
	}

	bool SerializeFromMismatchedTag(const FPropertyTag& Tag, FStructuredArchive::FSlot Slot);

	UPROPERTY(EditAnywhere, Category = Attribute)
	EMaterialCacheAttribute Attribute = EMaterialCacheAttribute::Mask;

	UPROPERTY(EditAnywhere, Category = Attribute)
	FName Name;
};

template<>
struct TStructOpsTypeTraits<FMaterialCacheAttributeDecl> : TStructOpsTypeTraitsBase2<FMaterialCacheAttributeDecl>
{
	enum
	{
		WithStructuredSerializeFromMismatchedTag = true
	};
};

/** All default attributes */
inline FMaterialCacheAttributeDecl DefaultMaterialCacheAttributes[] = {
	EMaterialCacheAttribute::BaseColor,
	EMaterialCacheAttribute::Roughness,
	EMaterialCacheAttribute::Normal,
	EMaterialCacheAttribute::Specular,
	EMaterialCacheAttribute::Metallic,
	EMaterialCacheAttribute::Opacity
};

inline bool IsMaterialCacheFormatSingleSource(EPixelFormat Format)
{
	return GPixelFormats[Format].NumComponents == 1;
}

USTRUCT(ScriptPackage=Engine)
struct FMaterialCacheLayer
{
	GENERATED_BODY()

	/** The intermediate (transient) render format */
	UPROPERTY(VisibleAnywhere, Category = Layer)
	TEnumAsByte<EPixelFormat> RenderFormat = PF_Unknown;

	/** The compressed (stored) format */
	UPROPERTY(VisibleAnywhere, Category = Layer)
	TEnumAsByte<EPixelFormat> StorageFormat = PF_Unknown;

	/** Total number of components in this layer */
	UPROPERTY()
	uint8 ComponentCount = 0;

	/** Is this layer stored in SRGB? */
	UPROPERTY(VisibleAnywhere, Category = Layer)
	bool bIsSRGB = false;

	/** Is this layer stored in YCoCg? */
	UPROPERTY(VisibleAnywhere, Category = Layer)
	bool bYCoCg = false;

	/** World space normals? */
	UPROPERTY(VisibleAnywhere, Category = Layer)
	bool bWorldSpaceNormals = false;

	/** Optional, attribute identity */
	UPROPERTY(VisibleAnywhere, Category = Layer)
	EMaterialCacheAttributeIdentity Identity = EMaterialCacheAttributeIdentity::None;

	/** All contained attributes, carrying the names the declaring tag resolved for them */
	UPROPERTY(VisibleAnywhere, Category = Layer)
	TArray<FMaterialCacheAttributeDecl> Attributes;
};

using FMaterialCacheLayerArray = TArray<FMaterialCacheLayer, TInlineAllocator<MaterialCacheMaxRuntimeLayers>>;

/** Thread safe tag layout */
struct FMaterialCacheTagLayout
{
	/** Optional, tag guid */
	FGuid Guid;

	/** All runtime layers of this tag */
	FMaterialCacheLayerArray Layers;
};

inline uint8 GetMaterialCacheAttributeComponentCount(EMaterialCacheAttribute Attribute, bool bIsStore)
{
	switch (Attribute)
	{
	case EMaterialCacheAttribute::BaseColor:
		return 3;
	case EMaterialCacheAttribute::Normal:
		// Tangent-space stores .xy, world-space stores .xyz, see GetMaterialCacheLayerAttributeComponentCount
		return bIsStore ? 2 : 3;
	case EMaterialCacheAttribute::Roughness:
		return 1;
	case EMaterialCacheAttribute::Specular:
		return 1;
	case EMaterialCacheAttribute::Metallic:
		return 1;
	case EMaterialCacheAttribute::Opacity:
		return 1;
	case EMaterialCacheAttribute::WorldPosition:
		return 3;
	case EMaterialCacheAttribute::WorldHeight:
		return 1;
	case EMaterialCacheAttribute::SurfaceDistance:
		return 1;
	case EMaterialCacheAttribute::Mask:
		return 1;
	case EMaterialCacheAttribute::Float:
		return 1;
	case EMaterialCacheAttribute::Displacement:
		return 1;
	}

	checkNoEntry();
	return 0;
}

inline FString GetMaterialCacheAttributeDecoration(EMaterialCacheAttribute Attribute)
{
	switch (Attribute)
	{
	case EMaterialCacheAttribute::BaseColor:
		return TEXT("BaseColor");
	case EMaterialCacheAttribute::Normal:
		return TEXT("Normal");
	case EMaterialCacheAttribute::Roughness:
		return TEXT("Roughness");
	case EMaterialCacheAttribute::Specular:
		return TEXT("Specular");
	case EMaterialCacheAttribute::Metallic:
		return TEXT("Metallic");
	case EMaterialCacheAttribute::Opacity:
		return TEXT("Opacity");
	case EMaterialCacheAttribute::WorldPosition:
		return TEXT("WorldPosition");
	case EMaterialCacheAttribute::WorldHeight:
		return TEXT("WorldHeight");
	case EMaterialCacheAttribute::SurfaceDistance:
		return TEXT("SurfaceDistance");
	case EMaterialCacheAttribute::Mask:
		return TEXT("Mask");
	case EMaterialCacheAttribute::Float:
		return TEXT("Float");
	case EMaterialCacheAttribute::Displacement:
		return TEXT("Displacement");
	}

	checkNoEntry();
	return TEXT("");
}

inline FString GetMaterialCacheAttributeDisplayName(const FMaterialCacheAttributeDecl& Declaration)
{
	return Declaration.Name.IsNone() ? GetMaterialCacheAttributeDecoration(Declaration.Attribute) : Declaration.Name.ToString();
}

inline bool IsMaterialCacheAttributeDerived(EMaterialCacheAttribute Attribute)
{
	switch (Attribute)
	{
	default:
		return false;
	case EMaterialCacheAttribute::SurfaceDistance:
		return true;
	}
}

template<typename A>
void ResolveMaterialCacheAttributeNames(TArray<FMaterialCacheAttributeDecl, A>& Attributes)
{
	TSet<FName> TakenNames;
	TakenNames.Reserve(Attributes.Num());

	for (FMaterialCacheAttributeDecl& Declaration : Attributes)
	{
		const FString BaseName = GetMaterialCacheAttributeDisplayName(Declaration);

		FName Name(*BaseName);

		for (int32 Suffix = 1; TakenNames.Contains(Name); Suffix++)
		{
			Name = FName(*FString::Printf(TEXT("%s_%d"), *BaseName, Suffix));
		}

		TakenNames.Add(Name);
		Declaration.Name = Name;
	}
}

inline bool MaterialCacheAttributeIdentityTest(
	TArray<FMaterialCacheAttributeDecl>& Attributes,
	const TConstArrayView<EMaterialCacheAttribute>& IdentityAttributes,
	TArray<FMaterialCacheAttributeDecl>& OutConsumed)
{
	auto FindAttribute = [&Attributes](EMaterialCacheAttribute Attribute)
	{
		return Attributes.IndexOfByPredicate([Attribute](const FMaterialCacheAttributeDecl& Declaration)
		{
			return Declaration.Attribute == Attribute;
		});
	};

	// Check if the current attribute set contains all identity attributes
	for (EMaterialCacheAttribute IdentityAttribute : IdentityAttributes)
	{
		if (FindAttribute(IdentityAttribute) == INDEX_NONE)
		{
			return false;
		}
	}

	// Identity valid, take one of each identity attribute, in identity order
	OutConsumed.Reset(IdentityAttributes.Num());

	for (EMaterialCacheAttribute IdentityAttribute : IdentityAttributes)
	{
		const int32 Index = FindAttribute(IdentityAttribute);
		OutConsumed.Add(Attributes[Index]);
		Attributes.RemoveAt(Index);
	}

	return true;
}

inline uint8 GetMaterialCacheLayerAttributeComponentCount(const FMaterialCacheLayer& Layer, int32 AttributeIndex, bool bIsStore)
{
	const EMaterialCacheAttribute Attribute = Layer.Attributes[AttributeIndex].Attribute;

	if (bIsStore && Attribute == EMaterialCacheAttribute::Normal && Layer.bWorldSpaceNormals)
	{
		return 4;
	}

	return GetMaterialCacheAttributeComponentCount(Attribute, bIsStore);
}

inline uint8 GetMaterialCacheLayerAttributeSwizzleOffset(const FMaterialCacheLayer& Layer, int32 AttributeIndex, bool bIsStore)
{
	checkf(Layer.Attributes.IsValidIndex(AttributeIndex), TEXT("Attribute not present in layer"));

	uint8 Offset = 0;

	for (int32 i = 0; i < AttributeIndex; i++)
	{
		Offset += GetMaterialCacheLayerAttributeComponentCount(Layer, i, bIsStore);
	}

	return Offset;
}

inline FString GetMaterialCacheLayerDecoration(const FMaterialCacheLayer& Layer)
{
	switch (Layer.Identity)
	{
		case EMaterialCacheAttributeIdentity::None:
			break;
		case EMaterialCacheAttributeIdentity::BaseColorRoughness:
			return TEXT("BaseColorSpecular");
		case EMaterialCacheAttributeIdentity::NormalSpecularOpacity:
			return TEXT("NormalSpecularOpacity");
		case EMaterialCacheAttributeIdentity::MetallicWorldPositionOffset:
			return TEXT("MetallicWorldPositionOffset");
		case EMaterialCacheAttributeIdentity::RoughnessMetallic:
			return TEXT("RoughnessMetallic");
		case EMaterialCacheAttributeIdentity::Displacement:
			return TEXT("Displacement");
	}

	FString Composite;

	for (const FMaterialCacheAttributeDecl& Declaration : Layer.Attributes)
	{
		Composite += GetMaterialCacheAttributeDisplayName(Declaration);
	}

	return Composite;
}

struct FMaterialCachePackInfo
{
	/** Enable compression in general? */
	bool bEnableCompression = true;

	/** Enable YCoCg for base color storage? */
	bool bEnableBaseColorHQ = true;

	/** Enable separate storage for normals? */
	bool bEnableNormalHQ = true;

	/** Store normals in world space? */
	bool bWorldSpaceNormals = false;
};

/** Try to pack all attributes down to a set of runtime layers */
template<typename A>
void PackMaterialCacheAttributeLayers(TArray<FMaterialCacheAttributeDecl>& Attributes, const FMaterialCachePackInfo& Info, TArray<FMaterialCacheLayer, A>& Out)
{
	ResolveMaterialCacheAttributeNames(Attributes);

	/** First, try to find the set of identities that we can optimally represent */
	TArray<FMaterialCacheAttributeDecl> Consumed;

	if (MaterialCacheDebugUseIdentities)
	{
		// BaseColor.xyz Roughness.w (-YCoCg)
		if (!Info.bEnableBaseColorHQ && MaterialCacheAttributeIdentityTest(Attributes, TConstArrayView<EMaterialCacheAttribute>({ EMaterialCacheAttribute::BaseColor, EMaterialCacheAttribute::Roughness }), Consumed))
		{
			FMaterialCacheLayer Layer;
			Layer.Identity = EMaterialCacheAttributeIdentity::BaseColorRoughness;
			Layer.Attributes = Consumed;
			Layer.RenderFormat = PF_R8G8B8A8;
			Layer.StorageFormat = PF_DXT5;
			Layer.ComponentCount = 4;
			Layer.bIsSRGB = true;
			Out.Add(Layer);
		}

		// Normal.xy Specular.z Opacity.w, tangent space only as world space needs three components
		if (!Info.bEnableNormalHQ && !Info.bWorldSpaceNormals && MaterialCacheAttributeIdentityTest(Attributes, TConstArrayView<EMaterialCacheAttribute>({ EMaterialCacheAttribute::Normal, EMaterialCacheAttribute::Specular, EMaterialCacheAttribute::Opacity }), Consumed))
		{
			FMaterialCacheLayer Layer;
			Layer.Identity = EMaterialCacheAttributeIdentity::NormalSpecularOpacity;
			Layer.Attributes = Consumed;
			Layer.RenderFormat = PF_A2B10G10R10;
			Layer.StorageFormat = PF_DXT5;
			Layer.ComponentCount = 4;
			Layer.bWorldSpaceNormals = Info.bWorldSpaceNormals;
			Out.Add(Layer);
		}

		// Specular.x Roughness.y Metallic.z Opacity.w
		if (MaterialCacheAttributeIdentityTest(Attributes, TConstArrayView<EMaterialCacheAttribute>({ EMaterialCacheAttribute::Specular, EMaterialCacheAttribute::Roughness, EMaterialCacheAttribute::Metallic, EMaterialCacheAttribute::Opacity }), Consumed))
		{
			FMaterialCacheLayer Layer;
			Layer.Identity = EMaterialCacheAttributeIdentity::SpecularRoughnessMetallicOpacity;
			Layer.Attributes = Consumed;
			Layer.RenderFormat = PF_A2B10G10R10;
			Layer.StorageFormat = PF_DXT5;
			Layer.ComponentCount = 4;
			Out.Add(Layer);
		}

		// Metallic.x WorldPosition.yzw
		if (MaterialCacheAttributeIdentityTest(Attributes, TConstArrayView<EMaterialCacheAttribute>({ EMaterialCacheAttribute::Metallic, EMaterialCacheAttribute::WorldPosition }), Consumed))
		{
			FMaterialCacheLayer Layer;
			Layer.Identity = EMaterialCacheAttributeIdentity::MetallicWorldPositionOffset;
			Layer.Attributes = Consumed;
			Layer.RenderFormat = PF_R8G8B8A8;
			Layer.StorageFormat = PF_DXT5;
			Layer.ComponentCount = 4;
			Out.Add(Layer);
		}

		// Roughness.x Metallic.y
		if (MaterialCacheAttributeIdentityTest(Attributes, TConstArrayView<EMaterialCacheAttribute>({ EMaterialCacheAttribute::Roughness, EMaterialCacheAttribute::Metallic }), Consumed))
		{
			FMaterialCacheLayer Layer;
			Layer.Identity = EMaterialCacheAttributeIdentity::RoughnessMetallic;
			Layer.Attributes = Consumed;
			Layer.RenderFormat = PF_R8G8;
			Layer.StorageFormat = PF_BC7;
			Layer.ComponentCount = 2;
			Out.Add(Layer);
		}

		// Displacement.x
		if (MaterialCacheAttributeIdentityTest(Attributes, TConstArrayView<EMaterialCacheAttribute>({ EMaterialCacheAttribute::Displacement }), Consumed))
		{
			FMaterialCacheLayer Layer;
			Layer.Identity = EMaterialCacheAttributeIdentity::Displacement;
			Layer.Attributes = Consumed;
			Layer.RenderFormat  = PF_G16;
			Layer.StorageFormat = PF_BC4;
			Layer.ComponentCount = 1;
			Out.Add(Layer);
		}
	}

	/** After that, try to pack together the attributes automatically */

	// TODO[MP]: We're currently allocating a separate layer for each attribute
	// This is temporary of course, we can pack similar attributes down to the same
	// layer which avoids VT limitations. One problem at a time.

	for (const FMaterialCacheAttributeDecl& Declaration : Attributes)
	{
		FMaterialCacheLayer Layer;
		Layer.Attributes.Add(Declaration);

		switch (Declaration.Attribute)
		{
		case EMaterialCacheAttribute::BaseColor:
			Layer.RenderFormat  = PF_R8G8B8A8;
			Layer.StorageFormat = PF_DXT5;
			Layer.bYCoCg        = Info.bEnableBaseColorHQ;
			Layer.bIsSRGB       = !Info.bEnableBaseColorHQ;
			break;
		case EMaterialCacheAttribute::Normal:
			// World space holds the two-normal pack, tangent space packs xy
			Layer.RenderFormat       = Info.bWorldSpaceNormals ? PF_FloatRGBA : PF_R8G8;
			Layer.StorageFormat      = Info.bWorldSpaceNormals ? PF_BC7 : PF_BC5;
			Layer.bWorldSpaceNormals = Info.bWorldSpaceNormals;
			break;
		case EMaterialCacheAttribute::Roughness:
		case EMaterialCacheAttribute::Specular:
		case EMaterialCacheAttribute::Metallic:
		case EMaterialCacheAttribute::Opacity:
			Layer.RenderFormat  = PF_R8;
			Layer.StorageFormat = PF_DXT1;
			break;
		case EMaterialCacheAttribute::WorldPosition:
			Layer.RenderFormat  = PF_R8G8B8A8;
			Layer.StorageFormat = PF_DXT5;
			break;
		case EMaterialCacheAttribute::WorldHeight:
			Layer.RenderFormat  = PF_R16F;
			Layer.StorageFormat = PF_R16F;
			break;
		case EMaterialCacheAttribute::SurfaceDistance:
			Layer.RenderFormat  = PF_G16;
			Layer.StorageFormat = PF_G16;
			break;
		case EMaterialCacheAttribute::Mask:
			Layer.RenderFormat  = PF_R8;
			Layer.StorageFormat = PF_DXT1;
			break;
		case EMaterialCacheAttribute::Float:
			Layer.RenderFormat  = PF_R32_FLOAT;
			Layer.StorageFormat = PF_R32_FLOAT;
			break;
		case EMaterialCacheAttribute::Displacement:
			Layer.RenderFormat  = PF_G16;
			Layer.StorageFormat = PF_BC4;
			break;
		}

		Layer.ComponentCount = GetMaterialCacheLayerAttributeComponentCount(Layer, 0, true);
		Out.Add(Layer);
	}

	if (!Info.bEnableCompression)
	{
		for (FMaterialCacheLayer& Layer : Out)
		{
			Layer.StorageFormat = Layer.RenderFormat;
			Layer.bYCoCg        = false;
			Layer.bIsSRGB       = false;
		}
	}
}

template<typename A>
void PackMaterialCacheAttributeLayers(const TConstArrayView<FMaterialCacheAttributeDecl>& Attributes, const FMaterialCachePackInfo& Info, TArray<FMaterialCacheLayer, A>& Out)
{
	TArray<FMaterialCacheAttributeDecl> AttributesCopy(Attributes);
	PackMaterialCacheAttributeLayers(AttributesCopy, Info, Out);
}

template<typename A>
void PackMaterialCacheAttributeLayers(const TConstArrayView<FMaterialCacheAttributeDecl>& Attributes, TArray<FMaterialCacheLayer, A>& Out)
{
	TArray<FMaterialCacheAttributeDecl> AttributesCopy(Attributes);
	PackMaterialCacheAttributeLayers(AttributesCopy, FMaterialCachePackInfo {}, Out);
}
