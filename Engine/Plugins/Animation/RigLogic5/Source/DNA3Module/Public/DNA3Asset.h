// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "DNA3RigLODs.h"
#include "UObject/Object.h"
#include "UObject/ObjectMacros.h"
#include "UObject/PerPlatformProperties.h"
#include "Templates/SharedPointer.h"
#include "Templates/ValueOrError.h"

#include <n2io/PersistentId.h>

#include "DNA3Asset.generated.h"

class FDNA3Image;
class FDNA3ImageBulkData;
class FObjectPostSaveRootContext;
class FObjectPreSaveContext;
class ITargetPlatform;
class UDNA3AssetImportData;

// A DNA3 object's PersistentId where an id is a UPROPERTY; C++ signatures take n2io::PersistentId.
// Default-constructed it names no object.
USTRUCT(BlueprintType)
struct FDNA3PersistentId
{
	GENERATED_BODY()

	FDNA3PersistentId() = default;

	explicit FDNA3PersistentId(n2io::PersistentId Id) :
		Hi(Id.hi),
		Lo(Id.lo)
	{
	}

	n2io::PersistentId GetId() const
	{
		return n2io::PersistentId(Hi, Lo);
	}

	bool operator==(const FDNA3PersistentId& Other) const
	{
		return Hi == Other.Hi && Lo == Other.Lo;
	}

	// The id's high 64 bits.
	UPROPERTY(EditAnywhere, Category = "DNA3")
	uint64 Hi = 0;

	// The id's low 64 bits.
	UPROPERTY(EditAnywhere, Category = "DNA3")
	uint64 Lo = 0;
};

UENUM(BlueprintType)
enum class EDNA3ResidencyPolicy : uint8
{
	OnDemand UMETA(DisplayName = "On Demand"),
	Eager UMETA(DisplayName = "Eager"),
};

UENUM(BlueprintType)
enum class EDNA3EvictionPolicy : uint8
{
	Never UMETA(DisplayName = "Never"),
	WhenUnused UMETA(DisplayName = "When Unused"),
};

UENUM(BlueprintType)
enum class EDNA3ReadAheadPolicy : uint8
{
	Never UMETA(DisplayName = "Never"),
	WhenMeshStreams UMETA(DisplayName = "When Mesh Streams"),
};

// An Eager residency evicts Never, whatever eviction policy is set beside it: each policy is set per platform on its own.
namespace UE::DNA3Module
{
	inline constexpr EDNA3ResidencyPolicy EvictionFixingResidencyPolicy = EDNA3ResidencyPolicy::Eager;
	inline constexpr EDNA3EvictionPolicy FixedEvictionPolicy = EDNA3EvictionPolicy::Never;

	// The eviction a residency of ResidencyPolicy runs under where EvictionPolicy is set beside it.
	constexpr EDNA3EvictionPolicy EvictionPolicyUnder(EDNA3ResidencyPolicy ResidencyPolicy, EDNA3EvictionPolicy EvictionPolicy)
	{
		return ResidencyPolicy == EvictionFixingResidencyPolicy ? FixedEvictionPolicy : EvictionPolicy;
	}
}

// What a cook for a game keeps of the image. The values are stored: an enumerator is added at the end, never between.
UENUM(BlueprintType)
enum class EDNA3CookedContent : uint8
{
	// The units a rig is made from and names its morph targets by: DNA3's runtime preset, the mesh-to-channel pairs, and
	// every unit of a type the image extension states as its own (the compiled units).
	Runtime = 0 UMETA(DisplayName = "RigLogic only"),
	// Every unit the editor's image holds: the geometry and the names, symmetries, parts and shaders no rig reads besides.
	Everything = 1 UMETA(DisplayName = "Everything"),
	// The units a rig that restores its compiled units reads, and the names its morph targets go by: of the source units a
	// compile reads, those no compiled unit stands in for (the id tables among them). A compiled unit whose restore is
	// refused compiles from the source the cook kept, the rig kept whole, in one error; one whose source it left out leaves
	// the rig the coarser LODs that stand without it, the finer ones refused, and no rig where none does. A cook fails
	// where the units do not restore under the configuration it states for the target.
	Compiled = 2 UMETA(DisplayName = "Compiled units only"),
};

// An EDNA3CookedContent by platform.
USTRUCT()
struct FPerPlatformDNA3CookedContent : public FPerPlatformInt
{
	GENERATED_BODY()

	FPerPlatformDNA3CookedContent()
		: FPerPlatformInt(static_cast<int32>(EDNA3CookedContent::Runtime))
	{
	}
};

// A DNA3 asset's LOD limit and residency policies on one platform: the class defaults as constructed, the project's
// (IDNA3ImageExtension::GetProjectSettings), or an asset's effective ones.
USTRUCT(BlueprintType)
struct FDNA3AssetSettings
{
	GENERATED_BODY()

	FDNA3AssetSettings() = default;
	// The five per-platform values resolved for Platform: its entry, its group's where it has none, else the default; a
	// game, which holds no entry, the default. A policy value no enumerator holds resolves to OnDemand, or to Never.
	DNA3MODULE_API FDNA3AssetSettings(const FPerPlatformInt& InMinLOD, const FPerPlatformInt& InMaxLOD, const FPerPlatformInt& InResidencyPolicy, const FPerPlatformInt& InEvictionPolicy,
		const FPerPlatformInt& InReadAheadPolicy, FName Platform);

	UPROPERTY(BlueprintReadOnly, Category = "RigLogic 5")
	int32 MinLOD = 0;

	UPROPERTY(BlueprintReadOnly, Category = "RigLogic 5")
	int32 MaxLOD = static_cast<int32>(FDNA3LODLimit().Max);

	UPROPERTY(BlueprintReadOnly, Category = "RigLogic 5")
	EDNA3ResidencyPolicy ResidencyPolicy = EDNA3ResidencyPolicy::OnDemand;

	// The default of every asset and of the project, every platform: a streamed rig keeps no finer LOD past the eviction
	// delay behind its last use.
	UPROPERTY(BlueprintReadOnly, Category = "RigLogic 5")
	EDNA3EvictionPolicy EvictionPolicy = EDNA3EvictionPolicy::WhenUnused;

	// The default of every asset and of the project, every platform: no frame end reads a mesh's streaming.
	UPROPERTY(BlueprintReadOnly, Category = "RigLogic 5")
	EDNA3ReadAheadPolicy ReadAheadPolicy = EDNA3ReadAheadPolicy::Never;
};

// An EDNA3ResidencyPolicy by platform.
USTRUCT()
struct FPerPlatformDNA3ResidencyPolicy : public FPerPlatformInt
{
	GENERATED_BODY()

	FPerPlatformDNA3ResidencyPolicy()
		: FPerPlatformInt(static_cast<int32>(FDNA3AssetSettings().ResidencyPolicy))
	{
	}

	explicit FPerPlatformDNA3ResidencyPolicy(EDNA3ResidencyPolicy Value)
		: FPerPlatformInt(static_cast<int32>(Value))
	{
	}
};

// An EDNA3EvictionPolicy by platform.
USTRUCT()
struct FPerPlatformDNA3EvictionPolicy : public FPerPlatformInt
{
	GENERATED_BODY()

	FPerPlatformDNA3EvictionPolicy()
		: FPerPlatformInt(static_cast<int32>(FDNA3AssetSettings().EvictionPolicy))
	{
	}

	explicit FPerPlatformDNA3EvictionPolicy(EDNA3EvictionPolicy Value)
		: FPerPlatformInt(static_cast<int32>(Value))
	{
	}
};

// An EDNA3ReadAheadPolicy by platform.
USTRUCT()
struct FPerPlatformDNA3ReadAheadPolicy : public FPerPlatformInt
{
	GENERATED_BODY()

	FPerPlatformDNA3ReadAheadPolicy()
		: FPerPlatformInt(static_cast<int32>(FDNA3AssetSettings().ReadAheadPolicy))
	{
	}

	explicit FPerPlatformDNA3ReadAheadPolicy(EDNA3ReadAheadPolicy Value)
		: FPerPlatformInt(static_cast<int32>(Value))
	{
	}
};

// Fragments of one DNA3 asset, or of the assets one composition names, held as a byte-stable image read
// zero-copy at runtime. Fully validated at import and at a cook; a cooked image is trusted behind the load and
// unit layout gates. A game streams the stored layout; an editor holds the whole image unless a.RigLogic5.StreamInEditor.
UCLASS(MinimalAPI, BlueprintType, meta = (DisplayName = "DNA3"))
class UDNA3Asset : public UObject
{
	GENERATED_BODY()

public:
	UDNA3Asset();
	// Declared here, not by the generated code: the bulk data has no default and its type is not visible there.
	UDNA3Asset(FVTableHelper& Helper);

#if WITH_EDITORONLY_DATA
	// Where the image was imported from, and what it holds.
	UPROPERTY(VisibleAnywhere, Instanced, Category = "Import")
	TObjectPtr<UDNA3AssetImportData> AssetImportData;
#endif

	// Whether ResidencyPolicy, EvictionPolicy and ReadAheadPolicy are the asset's own; off, the default, the project's
	// (Project Settings > RigLogic 5) apply and the three are ignored.
	UPROPERTY(EditAnywhere, Category = "DNA3")
	bool bOverrideResidency = false;

	// Which LODs of a streamed rig are resident, by platform: OnDemand the LOD in use and every coarser one, Eager every
	// LOD. a.RigLogic5.ResidencyPolicy overrides it by the enumerator's name.
	UPROPERTY(EditAnywhere, Category = "DNA3", meta = (EditCondition = "bOverrideResidency"))
	FPerPlatformDNA3ResidencyPolicy ResidencyPolicy;

	// Under OnDemand, by platform, whether finer LODs no character uses are evicted a.RigLogic5.ResidencyEvictionDelay
	// seconds after their last use (WhenUnused) or stay (Never); a platform whose ResidencyPolicy is Eager ignores it.
	// a.RigLogic5.EvictionPolicy overrides it by the enumerator's name.
	UPROPERTY(EditAnywhere, Category = "DNA3", meta = (EditCondition = "bOverrideResidency"))
	FPerPlatformDNA3EvictionPolicy EvictionPolicy;

	// Under OnDemand, by platform, whether a frame end reads the streaming of the meshes holding the rig (WhenMeshStreams)
	// or never (Never: the finer rig LOD is asked by the first update at the finer mesh LOD; until it arrives the character
	// evaluates its coarser rig LOD); a platform whose ResidencyPolicy is Eager ignores it. a.RigLogic5.ReadAheadPolicy
	// overrides it by the enumerator's name.
	UPROPERTY(EditAnywhere, Category = "DNA3", meta = (EditCondition = "bOverrideResidency"))
	FPerPlatformDNA3ReadAheadPolicy ReadAheadPolicy;

	// Whether MinLOD and MaxLOD are the asset's own; off, the default, the project's per platform (Project
	// Settings > RigLogic 5) apply and the two are ignored.
	UPROPERTY(EditAnywhere, Category = "LODs", meta = (DisplayName = "Override LOD Limit"))
	bool bOverrideLODLimit = false;

	// The minimum rig LOD a platform evaluates; the minimum is the finest end, the LOD 0 side, and the maximum the
	// coarsest (LOD 0, the default, is the finest): a mesh LOD whose rig LOD is finer
	// evaluates at this one, and no finer LOD is ever loaded.
	UPROPERTY(EditAnywhere, Category = "LODs", meta = (DisplayName = "Minimum LOD", EditCondition = "bOverrideLODLimit"))
	FPerPlatformInt MinLOD;

	// The maximum rig LOD a platform evaluates: a mesh LOD whose rig LOD is coarser evaluates at this one, and no coarser
	// LOD's own data is ever loaded. 255, the default, is every rig's last LOD. A value past the rig's LODs is held to
	// them, with a warning.
	UPROPERTY(EditAnywhere, Category = "LODs", meta = (DisplayName = "Maximum LOD", EditCondition = "bOverrideLODLimit"))
	FPerPlatformInt MaxLOD;

#if WITH_EDITORONLY_DATA
	// What a platform's cook for a game keeps, by platform: RigLogic only, the default; Everything (the geometry, names,
	// symmetries, parts and shaders besides); Compiled units only (no source unit a compile reads). Every level keeps what
	// the rig reads. Nothing of the plugin's reads more: a game's own code does, through GetImage's TryLockToFetch. A cook
	// for an editor platform or a cooked editor keeps everything.
	UPROPERTY(EditAnywhere, Category = "Cooked Content")
	FPerPlatformDNA3CookedContent CookedContent;
#endif

	// Null where the stored bytes were refused (one error line said why and what fixes it) or a load ran off the game
	// thread with no PostLoad. A streamed image holds its Required units alone; units a fetch brings pass the unit
	// layout gate by whoever reads them. Game thread.
	DNA3MODULE_API TSharedPtr<const FDNA3Image> GetImage() const;
	// Changeable, for a fetch lock. Game thread.
	DNA3MODULE_API TSharedPtr<FDNA3Image> GetImage();
	// None where the asset holds fragments of one DNA3 asset. Stored: a fragment holds every composition of its
	// table, so the image cannot say which.
	DNA3MODULE_API n2io::PersistentId GetComposition() const;
	// The image extension's GetCookedConfiguration for the target the asset was cooked for, where its cooked package
	// carries one; empty for an asset no cook wrote.
	DNA3MODULE_API const TArray<uint8>& GetCookedConfiguration() const;
	// The DNA3 schema fingerprint (FDNA3Module::SchemaFingerprint) of the build that wrote the package the asset was
	// loaded from; unset for an asset no package was read into.
	DNA3MODULE_API TOptional<uint64> GetSchemaFingerprint() const;
	// Whether the last load read a cooked package.
	bool IsLoadedFromCookedPackage() const
	{
		return bLoadedFromCookedPackage;
	}
	// The effective MinLOD and MaxLOD of the platform that runs: a cooked package's are its target's, which its
	// cook resolved; an editor's the running platform's. Not yet held to a rig: a negative value is held to 0 and so
	// marked. Game thread.
	DNA3MODULE_API FDNA3LODLimit GetLODLimit() const;
	// The effective ResidencyPolicy, EvictionPolicy and ReadAheadPolicy, as GetLODLimit's pair; the console variables
	// force every asset on top of them.
	DNA3MODULE_API EDNA3ResidencyPolicy GetResidencyPolicy() const;
	DNA3MODULE_API EDNA3EvictionPolicy GetEvictionPolicy() const;
	DNA3MODULE_API EDNA3ReadAheadPolicy GetReadAheadPolicy() const;
	// The one resolution of the five settings for Platform (its defaults' for NAME_None; a game's cooked package holds its
	// target's alone): the LOD limit pair and the three policies each the asset's own where its override switch is on,
	// else the project's.
	DNA3MODULE_API FDNA3AssetSettings SettingsOf(FName Platform) const;

#if WITH_EDITOR
	// The one way an image enters an asset. False, nothing changed, for an image not IsFullyValidated (a streamed one
	// among them), one failing Create, or one holding a fragment outside the composition (or of a second asset where none). Records the image
	// and AssetImportData in the open transaction ahead of their first write. Game thread, no reader on another.
	DNA3MODULE_API bool Import(const TSharedRef<FDNA3Image>& InImage, n2io::PersistentId InComposition = n2io::PersistentId());
	// Why a cook's save for Target would fail, asked ahead of the cook: the judgement its PreSave makes, empty where the
	// save would store the image. Keeps no layout; a cooked image it builds is cached under the key the cook asks, and
	// the image's validation stands for the cook's as ValidateForCook's does. Game thread.
	DNA3MODULE_API FString PreflightCook(const ITargetPlatform* Target);
#endif

	// A cook's save fails, archive in error, for no image, a refused PreSave or none for its platform; it may run on a save
	// worker, so it changes no member. A transaction's archive, or one neither persistent nor counting memory, carries
	// nothing of the image. A load no PostLoad follows initializes the image here on the game thread.
	virtual void Serialize(FArchive& Ar) override;
	virtual void PostLoad() override;
	// The reads in flight no locked image holds are cancelled; the asset is not ready to finish until they land.
	virtual void BeginDestroy() override;
	virtual bool IsReadyForFinishDestroy() override;
	// A streamed image's inline data and resident units; where a locked image stands, the size the residency recorded.
	// Off the game thread UObject's size alone.
	virtual void GetResourceSizeEx(FResourceSizeEx& CumulativeResourceSize) override;
	// Waits for the fetches in flight over every image the asset handed out that still stands, so none reads the file
	// being written. Prepares a cook's save of a whole image on the game thread: validated once an image, then the
	// layout for the target, falling back to the image's own with one Warning where the extension refuses.
	virtual void PreSave(FObjectPreSaveContext SaveContext) override;
#if WITH_EDITOR
	// An editor's save: releases the saved layout of every DNA3 asset of the package; the engine calls it on the root
	// alone. A cook's save releases nothing.
	virtual void PostSaveRoot(FObjectPostSaveRootContext SaveContext) override;
	// Releases every saved layout: the cooker calls it on every object of a package it has done saving, every target
	// and every pass.
	virtual void ClearAllCachedCookedPlatformData() override;
	virtual void OnCookEvent(UE::Cook::ECookEvent CookEvent, UE::Cook::FCookEventContext& CookContext) override;
	// Invalid where no image is held, or a platform's MinLOD is coarser than its MaxLOD.
	virtual EDataValidationResult IsDataValid(FDataValidationContext& Context) const override;
	// An undo or a redo hands back the recorded image and bulk data; nothing is read again.
	virtual TSharedPtr<ITransactionObjectAnnotation> FactoryTransactionAnnotation(const ETransactionAnnotationCreationMode InCreationMode) const override;
	virtual void PostEditUndo(TSharedPtr<ITransactionObjectAnnotation> TransactionAnnotation) override;
#endif
#if WITH_EDITORONLY_DATA
	// From AssetImportData, or from the image where there is none (a cooked package) and a locked image stands.
	virtual void GetAssetRegistryTags(FAssetRegistryTagsContext Context) const override;
	// N2IO's and DNA3's revisions, the layout version and DNA3's schema fingerprint: a change of any recooks every asset
	// of the class. Facts of the build alone: the engine builds the schema on any thread, so it reads no registered object,
	// and walks the fingerprint rather than ask the module, which Get hands to another thread only once it is Ready: not
	// from its construction to the end of its StartupModule.
	static void AppendToClassSchema(FAppendToClassSchemaContext& Context);
#endif

private:
#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
	friend struct FDNA3AssetTestSeam;
#endif

	// Image, or none with one error line.
	void InitializeImage();
	// A streamed image replaced is kept for the save's wait while it stands.
	void ReplaceImage(const TSharedPtr<FDNA3Image>& InImage);
	// The image extension's OnImageReplaced, on the game thread alone: off it an async load's Serialize replaces the image
	// of an asset no find hands out yet, which no residency stands for.
	void NotifyImageReplaced();
#if WITH_EDITOR
	// Once an image: CookRefusal, empty where it passed.
	void ValidateForCook();
	// The cache key's one source: every input, "Name=Value".
	TArray<FString> CookKeyInputs(const ITargetPlatform* Target) const;
	// What Target's cooked layout keeps, by CookedContent's value for Target's platform. A cook for a target records the
	// target and CookedContent as a dependency of its save, answered again at each incremental cook.
	EDNA3CookedContent CookedContentOf(const ITargetPlatform* Target) const;
	// Null where none is made; the refusal Target's save fails with where the image extension refuses the image itself. A
	// cached value under CacheKey is taken only where it passes the gates a built one passes.
	TValueOrError<TSharedPtr<FDNA3ImageBulkData>, FString> CreateCookedLayout(const ITargetPlatform* Target, const FString& CacheKey) const;
#endif

	// The composition the asset holds the DNA3 assets of.
	UPROPERTY(VisibleAnywhere, Category = "DNA3")
	FDNA3PersistentId Composition;

	// Of no bytes beside a whole image. Replaced, never changed under a reader, but released ahead of the image's hand-out.
	TSharedRef<FDNA3ImageBulkData> BulkData;
	TSharedPtr<FDNA3Image> Image;
	// Read from a cooked package alone, which alone stores it.
	TArray<uint8> CookedConfiguration;
	TOptional<uint64> SchemaFingerprint;
	// Whether the last load read a cooked package: InitializeImage's schema fingerprint gate passes it, its rig reads on.
	bool bLoadedFromCookedPackage = false;
#if WITH_EDITOR
	struct FSavedLayout
	{
		TSharedPtr<FDNA3ImageBulkData> Layout;
		// The image extension's for the save's target; empty for an editor's save.
		TArray<uint8> CookedConfiguration;
		// Why the save's target is not cooked, empty where it is: its Serialize fails the save with it.
		FString Refusal;
		// SettingsOf the save's target: a cook's Serialize writes them.
		FDNA3AssetSettings Settings;
	};
	// By target: a cook's save writes only what its own target's PreSave made. A cook's entry stands until the next
	// PreSave for its target or ClearAllCachedCookedPlatformData, an editor's save's to its PostSaveRoot. Written on the
	// game thread outside a cook's Serialize, which reads it on a save worker.
	TMap<const ITargetPlatform*, FSavedLayout> SavedLayouts;
	TArray<TWeakPtr<const FDNA3Image>> ReplacedImages;
	// Written by ValidateForCook alone, read by a cook's Serialize.
	TWeakPtr<const FDNA3Image> ValidatedImage;
	FString CookRefusal;
	// What a cook's save for Target is to write: the settings, the layout or the refusal; unset where ValidateForCook
	// refused the image, which CookRefusal says.
	TOptional<FSavedLayout> PrepareCook(const ITargetPlatform* Target);
#endif
};
