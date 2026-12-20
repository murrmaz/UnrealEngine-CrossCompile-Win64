// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Engine/Engine.h"
#include "Engine/HitResult.h"
#include "Engine/StaticMesh.h"
#include "ImageCore.h"
#include "Math/Ray.h"
#include "MeshPaintVertexColorTypes.h"
#include "UObject/Package.h"
#include "MeshPaintHelpers.generated.h"

#define UE_API MESHPAINTINGTOOLSET_API

enum class EMeshPaintModeAction : uint8;

class FMeshPaintParameters;
class UImportVertexColorOptions;
class UTexture2D;
class UStaticMeshComponent;
class USkeletalMesh;
class IMeshPaintComponentAdapter;
class UPaintBrushSettings;
class FEditorViewportClient;
class UMeshComponent;
class USkeletalMeshComponent;
class UViewportInteractor;
class FViewport;
class FPrimitiveDrawInterface;
class FSceneView;
struct FStaticMeshComponentLODInfo;
struct FMeshDescription;
class UInteractiveTool;
class UInteractiveToolPropertySet;

enum class EMeshPaintDataColorViewMode : uint8;

/** Struct to hold MeshPaint settings on a per mesh basis */
struct UE_DEPRECATED(6.0, "Only the removed legacy mesh paint tools used this.") FInstanceTexturePaintSettings
{
	UTexture2D* SelectedTexture;
	int32 SelectedUVChannel;

	FInstanceTexturePaintSettings()
		: SelectedTexture(nullptr)
		, SelectedUVChannel(0)
	{}
	FInstanceTexturePaintSettings(UTexture2D* InSelectedTexture, int32 InSelectedUVSet)
		: SelectedTexture(InSelectedTexture)
		, SelectedUVChannel(InSelectedUVSet)
	{}

	void operator=(const FInstanceTexturePaintSettings& SrcSettings)
	{
		SelectedTexture = SrcSettings.SelectedTexture;
		SelectedUVChannel = SrcSettings.SelectedUVChannel;
	}
};

/** Unused since 6.0, only the removed legacy mesh paint tools used it. Kept because it is reflected. */
UENUM()
enum class ETexturePaintWeightTypes : uint8
{
	/** Lerp Between Two Textures using Alpha Value */
	AlphaLerp = 2 UMETA(DisplayName = "Alpha (Two Textures)"),

	/** Weighting Three Textures according to Channels*/
	RGB = 3 UMETA(DisplayName = "RGB (Three Textures)"),

	/**  Weighting Four Textures according to Channels*/
	ARGB = 4 UMETA(DisplayName = "ARGB (Four Textures)"),

	/**  Weighting Five Textures according to Channels */
	OneMinusARGB = 5 UMETA(DisplayName = "ARGB - 1 (Five Textures)")
};

/** Unused since 6.0, only the removed legacy mesh paint tools used it. Kept because it is reflected. */
UENUM()
enum class ETexturePaintWeightIndex : uint8
{
	TextureOne = 0,
	TextureTwo,
	TextureThree,
	TextureFour,
	TextureFive
};

/**
 * Deprecated in 6.0, kept for backwards compatibility until it is removed. Every member forwards to the plugin's topic
 * files, the selection members to the open mesh paint mode's selection (they do nothing, or return nothing, while the mode
 * is closed).
 */
UCLASS(MinimalAPI)
class UE_DEPRECATED(6.0, "UMeshPaintingSubsystem will be removed, the mesh paint helpers are no longer public. UE::MeshPaintingCore::SetInstanceVertexColors in MeshPaintInstanceVertexColors.h sets instance vertex colors.") UMeshPaintingSubsystem : public UEngineSubsystem
{
	GENERATED_BODY()

public:
	UE_API UMeshPaintingSubsystem();

	UE_API bool HasPaintableMesh(UActorComponent* Component);
	/** Removes vertex colors associated with the object */
	UE_API void RemoveInstanceVertexColors(UObject* Obj);

	/** Removes vertex colors associated with the mesh component */
	UE_API void RemoveComponentInstanceVertexColors(UStaticMeshComponent* StaticMeshComponent);

	/** Creates and returns a mesh paint texture that isn't attached to a mesh component */
	UE_API UTexture* CreateMeshPaintTexture(UObject* Outer, uint32 TextureSize);
	/** Creates mesh paint texture associated with the mesh component */
	UE_API void CreateComponentMeshPaintTexture(UStaticMeshComponent* StaticMeshComponent);
	UE_API void CreateComponentMeshPaintTexture(UStaticMeshComponent* StaticMeshComponent, FImageView const& InImage);

	/** Removes mesh paint texture associated with the mesh component */
	UE_API void RemoveComponentMeshPaintTexture(UStaticMeshComponent* StaticMeshComponent);

	/** Propagates per-instance vertex colors to the underlying Mesh for the given LOD Index */
	UE_API bool PropagateColorsToRawMesh(UStaticMesh* StaticMesh, int32 LODIndex, FStaticMeshComponentLODInfo& ComponentLODInfo);	

	/** Retrieves the Vertex Color buffer size for the given LOD level in the Mesh */
	UE_API uint32 GetVertexColorBufferSize(UMeshComponent* MeshComponent, int32 LODIndex, bool bInstance);
	
	/** Retrieves the resource size for the mesh paint texture on the component */
	UE_API uint32 GetMeshPaintTextureResourceSize(UMeshComponent* MeshComponent);

	/** Returns the number of loaded components with Texture assigned. */
	UE_API int32 GetMeshPaintTextureAssetUsageCount(UTexture const* Texture);

	/** Retrieves the vertex positions from the given LOD level in the Mesh */
	UE_API TArray<FVector> GetVerticesForLOD(const UStaticMesh* StaticMesh, int32 LODIndex);

	/** Retrieves the vertex colors from the given LOD level in the Mesh */
	UE_API TArray<FColor> GetColorDataForLOD(const UStaticMesh* StaticMesh, int32 LODIndex);

	/** Retrieves the per-instance vertex colors from the given LOD level in the StaticMeshComponent */
	UE_API TArray<FColor> GetInstanceColorDataForLOD(const UStaticMeshComponent* MeshComponent, int32 LODIndex);

	/** Sets the specific (LOD Index) per-instance vertex colors for the given StaticMeshComponent to the supplied Color array */
	UE_API void SetInstanceColorDataForLOD(UStaticMeshComponent* MeshComponent, int32 LODIndex, const TArray<FColor>& Colors);	
	
	/** Sets the specific (LOD Index) per-instance vertex colors for the given StaticMeshComponent to a single Color value */
	UE_API void SetInstanceColorDataForLOD(UStaticMeshComponent* MeshComponent, int32 LODIndex, const FColor FillColor, const FColor MaskColor);
	
	/** Fills all vertex colors for all LODs found in the given mesh component with Fill Color */
	UE_API void FillStaticMeshVertexColors(UStaticMeshComponent* MeshComponent, int32 LODIndex, const FColor FillColor, const FColor MaskColor);
	UE_API void FillSkeletalMeshVertexColors(USkeletalMeshComponent* MeshComponent, int32 LODIndex, const FColor FillColor, const FColor MaskColor);
	
	/** Sets all vertex colors for a specific LOD level in the SkeletalMesh to FillColor */
	UE_API void SetColorDataForLOD(USkeletalMesh* SkeletalMesh, int32 LODIndex, const FColor FillColor, const FColor MaskColor);

	UE_API void ApplyFillWithMask(FColor& InOutColor, const FColor& MaskColor, const FColor& FillColor);

	/** Forces the component to render LOD level at LODIndex instead of the view-based LOD level ( X = 0 means do not force the LOD, X > 0 means force the lod to X - 1 ) */
	UE_API void ForceRenderMeshLOD(UMeshComponent* Component, int32 LODIndex);

	UE_API void ClearMeshTextureOverrides(const IMeshPaintComponentAdapter& GeometryInfo, UMeshComponent* InMeshComponent);

	/** Applies vertex color painting found on LOD 0 to all lower LODs. */
	UE_API void ApplyVertexColorsToAllLODs(IMeshPaintComponentAdapter& GeometryInfo, UMeshComponent* InMeshComponent);

	/** Applies the vertex colors found in LOD level 0 to all contained LOD levels in the StaticMeshComponent */
	UE_API void ApplyVertexColorsToAllLODs(IMeshPaintComponentAdapter& GeometryInfo, UStaticMeshComponent* StaticMeshComponent);

	/** Applies the vertex colors found in LOD level 0 to all contained LOD levels in the SkeletalMeshComponent */
	UE_API void ApplyVertexColorsToAllLODs(IMeshPaintComponentAdapter& GeometryInfo, USkeletalMeshComponent* SkeletalMeshComponent);

	/** Returns the number of Mesh LODs for the given MeshComponent */
	UE_API int32 GetNumberOfLODs(const UMeshComponent* MeshComponent);

	/** OutNumLODs is set to number of Mesh LODs for the given MeshComponent and returns true, or returns false of given mesh component has no valid LODs */
	UE_API bool TryGetNumberOfLODs(const UMeshComponent* MeshComponent, int32& OutNumLODs);
	
	/** Returns the number of Texture Coordinates for the given MeshComponent */
	UE_API int32 GetNumberOfUVs(const UMeshComponent* MeshComponent, int32 LODIndex) const;

	/** Checks whether or not the mesh components contains per lod colors (for all LODs)*/
	UE_API bool DoesMeshComponentContainPerLODColors(const UMeshComponent* MeshComponent);

	/** Retrieves the number of bytes used to store the per-instance LOD vertex color data from the mesh component */
	UE_API void GetInstanceColorDataInfo(const UStaticMeshComponent* StaticMeshComponent, int32 LODIndex, int32& OutTotalInstanceVertexColorBytes);

	/** Generate texture weight color for given number of weights and the to-paint index */
	UE_API FLinearColor GenerateColorForTextureWeight(const int32 NumWeights, const int32 WeightIndex);

	/** Helper function to retrieve vertex color from a UTexture given a UVCoordinate */
	UE_API FColor PickVertexColorFromTextureData(const uint8* MipData, const FVector2D& UVCoordinate, const UTexture2D* Texture, const FColor ColorMask);	

	/** Map of geometry adapters for each selected mesh component */
	UE_API TSharedPtr<IMeshPaintComponentAdapter> GetAdapterForComponent(const UMeshComponent* InComponent) const;
	UE_API void AddToComponentToAdapterMap(const UMeshComponent* InComponent, const TSharedPtr<IMeshPaintComponentAdapter> InAdapter);

	UE_API TArray<UMeshComponent*> GetSelectedMeshComponents() const;
	UE_API void AddSelectedMeshComponents(const TArray<UMeshComponent*>& InComponents);
	UE_API bool FindHitResult(const FRay Ray, FHitResult& BestTraceResult);
	UE_API void ClearSelectedMeshComponents();
	UE_API TArray<UMeshComponent*> GetPaintableMeshComponents() const;
	UE_API void AddPaintableMeshComponent(UMeshComponent* InComponent);
	UE_API void ClearPaintableMeshComponents();
	UE_API TArray<FPerComponentVertexColorData> GetCopiedColorsByComponent() const;
	UE_API void SetCopiedColorsByComponent(TArray<FPerComponentVertexColorData>& InCopiedColors);
	UE_API void CacheSelectionData(const int32 PaintLODIndex, const int32 UVChannel);
	UE_API FIntPoint GetMinMaxUVChannelsToPaint() const;
	UE_API void ResetState();
	UE_API void Refresh();
	UE_API bool SelectionContainsPerLODColors() const;
	UE_API void ClearSelectionLODColors();
	UE_API void UpdatePaintSupportState();
	UE_API bool GetSelectionSupportsVertexPaint() const;
	UE_API bool GetSelectionSupportsTextureColorPaint() const;
	UE_API bool GetSelectionSupportsTextureAssetPaint() const;

	UE_API FImage const& GetCopiedTexture() const;
	UE_API void SetCopiedTexture(UTexture* InTexture);

public:
	/** Set by Refresh. The mesh paint mode's selection keeps its own flag, nothing reads this one. */
	bool bNeedsRecache;

	/** Unused since 6.0, only the removed legacy mesh paint tools set it. */
	UPROPERTY(Transient)
	TObjectPtr<UMeshComponent> LastPaintedComponent;
};

#undef UE_API
