// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#if WITH_VERSE_COMPILER || defined(__INTELLISENSE__)

#include "AssetRegistry/AssetData.h"
#include "Misc/Optional.h"
#include "Misc/StringBuilder.h"
#include "SolarisStringKey.h"
#include "Templates/UniquePtr.h"
#include "uLang/Common/Containers/Set.h"
#include "uLang/Common/Text/UTF8String.h"
#include "uLang/Common/Text/UTF8StringBuilder.h"
#include "UObject/SoftObjectPath.h"
#include "UObject/TopLevelAssetPath.h"
#include "VerseIndent.h"
#include "VerseVM/VVMVerseNativeTypeDesc.h"

class UVerseAssetsConfig;
struct FAssetData;
struct FVniTypeDesc;
struct FVerseAssetConfig;

namespace Verse::AssetReflection
{
	struct FModule;
}

// This specialization allows us to have FModule contain a collection of FModules.  In general
// UE doesn't like trying to generate TCallTraits on a struct still being compiled
template<>
struct TCallTraits<Verse::AssetReflection::FModule>
{
public:
	typedef Verse::AssetReflection::FModule ValueType;
	typedef Verse::AssetReflection::FModule& Reference;
	typedef const Verse::AssetReflection::FModule& ConstReference;
	typedef typename TCallTraitsParamTypeHelper<Verse::AssetReflection::FModule, false>::ParamType ParamType;
	typedef typename TCallTraitsParamTypeHelper<Verse::AssetReflection::FModule, false>::ConstParamType ConstPointerType;
};

namespace Verse::AssetReflection
{
struct IOverride;
struct IInstancedAsset;

using CUTF8String = uLang::CUTF8String;

// Controls the type or style of MakeAsset generated
enum class EMakeAssetType : uint8
{
	// Do not generate a MakeAsset
	None,

	// Use the original name for the type
	OriginalName,

	// Append '_asset' to the name of the type
	AssetSuffix,
};

enum class EAccessLevel : uint8
{
	Inherit,		// Used only by AccessLevelFromString and GetAccessSpecifier.  No access will be generated in the definition.
	Public,			// <public>
	Scoped,			// <scoped>
	Internal,		// <internal>
	EpicInternal,	// <epic_internal>
};

inline EAccessLevel NoEpicInternal(EAccessLevel AccessLevel)
{
	return AccessLevel != EAccessLevel::EpicInternal ? AccessLevel : EAccessLevel::Scoped;
}

SOLARIS_API uLang::CUTF8String GetAccessSpecifier(EAccessLevel AccessLevel, const char* PackageVersePath);
SOLARIS_API EAccessLevel AccessLevelFromString(const TCHAR* AccessLevel);

enum class ESuffix : uint8
{
	None,
	Asset,
};

// Returns the text of the suffix.  The resulting string may be empty but will not be nullptr.
const TCHAR* ToString(ESuffix Suffix);

// Information about a known asset type
struct FAssetType
{
	const FVniTypeDesc& ClassDesc;
	const FVniTypeDesc& PublifiedClassDesc; // If we don't have a publified class, then this will be the same as ClassDesc
	const Verse::AssetReflection::IOverride* AssetReflectionOverride{ nullptr };
	bool bIsInternal{ false };
	bool bAddedByOverride{ false };

	bool HasPublifiedClassDesc() const
	{
		return &PublifiedClassDesc != &ClassDesc;
	}

	EAccessLevel GetAccessLevel() const
	{
		if (HasPublifiedClassDesc() || !bIsInternal)
		{
			return EAccessLevel::Public;
		}
		if (bIsInternal)
		{
			return EAccessLevel::EpicInternal;
		}
		return EAccessLevel::Scoped;
	}

	// Helper methods for returning formatters
	auto ClassIdFmt() const;
	auto PublifiedClassIdFmt() const;
};

// Asset data associated with the asset type
struct FAsset
{
	const FAssetData& Data;
	const FAssetType& Type;
	const FAssetData RedirectorTarget;

	const FVerseAssetConfig* AssetTypeConfig; // Config associated with the asset type

	SOLARIS_API FString GetObjectPathString() const;
	SOLARIS_API FString GetAssetName(ESuffix InSuffix = ESuffix::None) const;
	SOLARIS_API EAccessLevel GetAccessLevel() const;

	EAccessLevel GetAccessLevelNoInternal() const
	{
		return NoEpicInternal(GetAccessLevel());
	}

	template <typename ResultType>
	ResultType* LoadObject() const
	{
		return Cast<ResultType>(LoadObjectInternal());
	}

	template <typename ResultType>
	ResultType* LoadObjectChecked(const TCHAR* What) const
	{
		ResultType* Result = LoadObject<ResultType>();
		ensureMsgf(Result != nullptr, TEXT("%s %s was not able to load."), What, *Data.GetObjectPathString());
		return Result;
	}

private:
	SOLARIS_API UObject* LoadObjectInternal() const;
};

// Returns the final target object path string for an FAsset if it has been redirected via ObjectRedirectors or CoreRedirects.
SOLARIS_API FString GetResolvedObjectPathString(const FAsset& Asset);

// Returns the final target object path string for a FSoftObjectPath if it has been redirected via ObjectRedirectors or CoreRedirects.
SOLARIS_API FString GetResolvedObjectPathString(const FSoftObjectPath& SoftObjectPath);

struct FRootModule;

struct FInstancedAssetQueryInput;
struct FInstancedAssetQueryOutput;
struct FInstancedAssetReflectionInput;
struct FInstancedAssetReflectionOutput;

// What a generated definition can be used as.  An asset can produce both kinds under different names:
// a class named after the asset, and a MakeAsset variable that may carry an "_asset" suffix (see
// EMakeAssetType), so a reference is only valid if it resolves to the kind the use site needs.
enum class EAssetDeclKind : uint8
{
	// A class.  Usable as a type, e.g. as the base class of a material instance.
	Type,

	// A data definition holding a value. Usable as an expression, not as a type.
	Value,
};

// Represents a verse definition that will be generated by an asset.
struct FDefinition
{
	FString Name;
	EAccessLevel AccessLevel{ EAccessLevel::Scoped };

	// Defaults to Type because most fragments emit a class; AddMakeAssetFragment overrides it.
	EAssetDeclKind Kind{ EAssetDeclKind::Type };

	// Format a definition's name and access level into a uLang string
	SOLARIS_API uLang::CUTF8String GetNameAndAccessAsString(const FInstancedAssetReflectionInput& Input) const;
};

// Collection of definitions and functors used to generate the verse code for an asset.
struct FInstancedAssetQueryOutput
{
	using FFragmentFunction = TFunction<void(FInstancedAssetReflectionOutput&, const FInstancedAssetReflectionInput&)>;

	// Only one of the three functors will be set for a fragment.  The begin/end definitions is the range of 
	// definitions associated with a fragment
	struct FFragment
	{
		FFragmentFunction Function;
		int32 BeginDefinitions;
		int32 EndDefinitions;
	};

	// Collection of functors to invoke to generate instance asset contents
	TArray<FFragment> Fragments;

	// Collection of definitions generated by the fragments
	TArray<FDefinition> Definitions;

	// Add a fragment with a single definition.
	void AddFragment(FDefinition&& InDefinition, const FFragmentFunction& InFunction)
	{
		AddFragment({ MoveTemp(InDefinition) }, InFunction);
	}

	// Add a fragment with a many definitions.
	SOLARIS_API void AddFragment(std::initializer_list<FDefinition>&& InDefinitions, const FFragmentFunction& InFunction);

	// Optional parameters for AddRedirectorAliasFragment
	struct FAliasParams
	{
		// The alias takes the access level of the asset, unless one is given.
		TOptional<EAccessLevel> AccessLevel = {};

		// An explicit type for assets reflected as typed values. If null or empty, the type is deduced from the asset class.
		// Must be a string literal, as the actual types only become available after manifest generation and verse compilation.
		const TCHAR* Type = nullptr;
	};

	// Add a redirector alias to the redirector target.
	SOLARIS_API void AddRedirectorAliasFragment(const FAliasParams& Params);
	// Add a redirector alias to the redirector target.
	void AddRedirectorAliasFragment()
	{
		AddRedirectorAliasFragment(FAliasParams());
	}

	// Add a redirector alias to the _asset data of the redirector target.
	SOLARIS_API void AddAssetRedirectorAliasFragment();

	// Add a MakeAsset for the given input
	SOLARIS_API void AddMakeAssetFragment(const FInstancedAssetQueryInput& Input);
	SOLARIS_API void AddMakeAssetFragment(const FInstancedAssetQueryInput& Input, EMakeAssetType MakeAssetType);

	// Add the default fragments for the given input
	void AddDefaultFragments(const FInstancedAssetQueryInput& Input)
	{
		AddMakeAssetFragment(Input);
	}

	SOLARIS_API void PreloadAsset(const FAssetData& AssetData);

	// Asks a DLC plugin cook to cook the asset without loading it, for a query that skips PreloadAsset because the asset
	// reflection cache already holds the asset's result. Returns true if the request was recorded; false in any other
	// process, where the asset cooks only if it is loaded.
	SOLARIS_API bool RequestCook(const FAssetData& AssetData);

	FInstancedAssetQueryOutput(TSet<FString>& InLoadingAssets, TArray<int>& InLoadingAssetIds)
		: LoadingAssets(InLoadingAssets)
		, LoadingAssetIds(InLoadingAssetIds)
	{
	}

private:
	TSet<FString>& LoadingAssets;
	TArray<int>& LoadingAssetIds;
};

struct FInstancedAssetQueryInput
{
	const FAsset& Asset;
	const UVerseAssetsConfig& AssetsConfig;	
	const bool bIsSceneGraphEnabled{ false };
	const bool bIsSceneGraphAnimationEnabled{ false };
	const bool bIsSkeletalMeshAsComponentEnabled{ false };
	const bool bProjectRequiresInternalAPI{ false };
	const bool bIsRedirector{ false };
	const uint32 VerseUploadedAtFNVersion{ 0 };
	// Set for a parent from another mount point, queried to be copied into the module (see FRootModule::AddExternalParentAssets):
	// a hash of what the copy's output depends on in the module copying it. A reflector that caches keeps copies apart by it.
	const TOptional<uint32> ExternalParentContextHash;

	EMakeAssetType GetDefaultMakeAssetType() const
	{
		return bIsRedirector ? EMakeAssetType::None : EMakeAssetType::OriginalName;
	}

	SOLARIS_API bool ShouldReflectType(bool bHasAccessToInstancedAsset) const;
};

struct FInstancedAssetReflectionOutput
{
	uLang::CUTF8StringBuilder& Manifest;
	uLang::CUTF8StringBuilder& DigestNotes;
	uLang::CUTF8StringBuilder& Redirectors;
	TSet<uLang::CUTF8String>& UsingPaths;
	TSet<uLang::CUTF8String>& DependencyPackages;
	TSet<FSoftObjectPath>& ClassImports;
};

struct FInstancedAssetReflectionInput
{
	const FAsset& Asset;
	const TArrayView<const FDefinition> Definitions;
	const UVerseAssetsConfig& AssetsConfig;
	const uLang::CUTF8String& PackageVersePath;
	const uLang::TSet<uLang::CUTF8String>& ReservedWords;
	const uint32 VerseUploadedAtFNVersion{ 0 };
	const uLang::CUTF8String& CurrentPath;
	const Verse::FIndent Indent;
	const FRootModule* RootModule;
	const bool bIsValidModulePath{ false };
	const bool bProjectRequiresInternalAPI{ false };
	const bool bIsSceneGraphEnabled{ false };
	const bool bIsSceneGraphAnimationEnabled{ false };
	const bool bIsSkeletalMeshAsComponentEnabled{ false };
	const bool bDefsInClasses{ true };

	SOLARIS_API uLang::CUTF8String GetFullPath() const;
	uLang::CUTF8String GetAccessSpecifier(EAccessLevel AccessLevel) const { return Verse::AssetReflection::GetAccessSpecifier(AccessLevel, *PackageVersePath); }
	uLang::CUTF8String GetAccessSpecifier() const { return GetAccessSpecifier(Asset.GetAccessLevel()); }

	// Helper methods for returning formatters
	auto AccessFmt(EAccessLevel AccessLevel) const;
	auto AccessFmt() const;
};

struct IOverride
{
	virtual ~IOverride() = default;

	virtual const FTopLevelAssetPath& GetVerseAssetClassPath() const = 0;
	virtual const FTopLevelAssetPath & GetUEAssetClassPath() const = 0;
	virtual FString GetAssetObjectPath(const FAssetData& Asset) const = 0;
	virtual FString GetAssetName(const FAssetData& Asset) const = 0;
};

struct FOverrideImpl : IOverride
{
	FOverrideImpl(const FTopLevelAssetPath& InVerseAssetClass, const FTopLevelAssetPath& InUEAssetClass)
		: VerseAssetClassPath(InVerseAssetClass)
		, UEAssetClassPath(InUEAssetClass)
	{
	}

	const virtual FTopLevelAssetPath& GetVerseAssetClassPath() const override
	{
		return VerseAssetClassPath;
	}

	const virtual FTopLevelAssetPath& GetUEAssetClassPath() const override
	{
		return UEAssetClassPath;
	}

private:
	FTopLevelAssetPath VerseAssetClassPath;
	FTopLevelAssetPath UEAssetClassPath;
};

struct AUTORTFM_OVERRIDE_MAY_DISABLE IInstancedAsset
{
	using FInstancedAssetQueryInput = Verse::AssetReflection::FInstancedAssetQueryInput;
	using FInstancedAssetQueryOutput = Verse::AssetReflection::FInstancedAssetQueryOutput;
	using FInstancedAssetReflectionInput = Verse::AssetReflection::FInstancedAssetReflectionInput;
	using FInstancedAssetReflectionOutput = Verse::AssetReflection::FInstancedAssetReflectionOutput;
	using FDefinition = Verse::AssetReflection::FDefinition;
	using EMakeAssetType = Verse::AssetReflection::EMakeAssetType;
	using ESuffix = Verse::AssetReflection::ESuffix;
	using EAccessLevel = Verse::AssetReflection::EAccessLevel;

	virtual ~IInstancedAsset() = default;

	// Return the name of the asset type associated with the interface implementation
	virtual const FString& GetAssetTypeName() const = 0;

	// Query for what to generated for the given type.
	virtual bool Query(FInstancedAssetQueryOutput& Output, const FInstancedAssetQueryInput& Input) const = 0;

	// Contributes reflector-owned configuration state to the asset manifest DDC key.  Handles the influence
	// of asset specific CVars which affect reflection, but aren't accessible from the Solaris plugin itself.
	virtual uint32 GetReflectionConfigHash() const { return 0; }

	// The object path of the asset this one is generated as a child of, or null.  Returned whether or not a class exists for it: a
	// parent under another mount point gets one copied into the manifest on demand (see FRootModule::AddExternalParentAssets).  A
	// path rather than the object, so that a reflector can answer without loading the asset (see the asset reflection cache).
	virtual FSoftObjectPath GetParentAsset(const FAssetData& AssetData, const FRootModule& RootModule) const
	{
		return FSoftObjectPath();
	}
};

struct FInstancedAssetImpl : IInstancedAsset
{
	FInstancedAssetImpl() = delete;

	FInstancedAssetImpl(const FString& InAssetTypeName)
		: AssetTypeName(InAssetTypeName)
	{
	}

	// Default implementations
	virtual const FString& GetAssetTypeName() const override { return AssetTypeName; }
	SOLARIS_API virtual bool Query(FInstancedAssetQueryOutput& Output, const FInstancedAssetQueryInput& Input) const override final;

protected:
	virtual bool CanAccessInstancedAsset(const FInstancedAssetQueryInput& Input) const = 0;
	virtual bool CanReflectWithoutSceneGraph() const { return bCanReflectWithoutSceneGraph; }
	virtual void AddRedirectorFragments(FInstancedAssetQueryOutput& Output, const FInstancedAssetQueryInput& Input) const = 0;
	virtual void QueryInstancedAsset(FInstancedAssetQueryOutput& Output, const FInstancedAssetQueryInput& Input) const = 0;

	FString AssetTypeName;
	bool bCanReflectWithoutSceneGraph{ false };
};

enum class EAssetValidationState : uint8
{
	Unknown,
	Duplicate,
	ConflictingModules,
	InvalidIdentifiers,
	InvalidModulePaths,
	Valid
};

struct FModuleAsset
{
	using FFragment = Verse::AssetReflection::FInstancedAssetQueryOutput::FFragment;
	using FDefinition = Verse::AssetReflection::FDefinition;
	using FAsset = Verse::AssetReflection::FAsset;

	FAsset Asset;
	TArray<FFragment> Fragments;
	TArray<FDefinition> Definitions;
	EAssetValidationState ValidationState = EAssetValidationState::Unknown;
	bool bIsDDCCached = false;
};

struct FRootModule;

// Helper structure that arranged the binary assets into a hierarchy based on the asset's module.
struct FModule
{
	FModule(const FRootModule* InRootModule)
		: RootModule_Ref(InRootModule)
	{}

	// Add the given asset entry into the given root module.  PathParts is 
	// a scratch array to avoid excessive allocations.
	void AddAsset(TArray<FString>& PathParts, FModuleAsset&& Asset);
	// Verifies that the asset can be included in the module.  For example, duplicate names are checked
	bool ValidateAsset(const FModuleAsset& Asset);
	void ComputeAccessLevel();
	EAccessLevel GetRequiredDefinitionAccessLevel() const;
	bool CheckModuleAccessLevel(EAccessLevel RequiredLevel) const;

	inline bool IsPublic() const
	{
		return AccessLevel == EAccessLevel::Public;
	}

	bool IsRootModule() const;

	inline const FRootModule* GetRootModule() const
	{
		return RootModule_Ref;
	}

	using EAccessLevel = Verse::AssetReflection::EAccessLevel;

	// Name of the module
	FString Name;

	// Parent Path of module
	FString ParentPath;

	// Assets belonging to this module
	TSortedMap<FString, FModuleAsset> Assets;

	// Collection of sub modules
	TSortedMap<FString, FModule> Submodules;

	// Collection of definition in the module
	TSolarisCaseSensitiveMap<FName> Definitions;

	// Collection of notes
	TArray<FString> Notes;

	// Assets belonging to this module
	TArray<FModuleAsset> DuplicateAssets;

	// Allowed access level for this module
	EAccessLevel AccessLevel = EAccessLevel::Public;

	// If true, the module is validated
	bool bIsValid = false;

private:
	const FRootModule* RootModule_Ref;
};

struct FRootModule : public FModule 
{
	FRootModule(
		const CUTF8String& InPackageVersePath,
		const uLang::TSet<uLang::CUTF8String>& InReservedWords,
		const uLang::TSet<uLang::CUTF8String>& InDefinitionReservedWords,
		TSet<uLang::CUTF8String>& OutUsingPaths,
		TSet<uLang::CUTF8String>& OutDependencyPackages,
		const uint32 InVerseUploadedAtFNVersion,
		const FString& InMountPoint
	) : FModule(this),
		PackageVersePath(InPackageVersePath),
		ReservedWords(InReservedWords),
		DefinitionReservedWords(InDefinitionReservedWords),
		UsingPaths(OutUsingPaths),
		DependencyPackages(OutDependencyPackages),
		VerseUploadedAtFNVersion(InVerseUploadedAtFNVersion),
		MountPoint(InMountPoint)
	{}

	/**
	* Attempts to resolve a Verse declaration string for a specific asset located within a module hierarchy.
	* 
	* This function traverses the module tree based on the provided ObjectPath to locate the asset's
	* containing module. If found and validated, it constructs a Verse compatible path reference.
	*
	* @param FolderPath  The folder path for the Unreal object (e.g., "/Game/Folder/..."); used to
	* identify the module hierarchy.
	* 
	* @param AssetName   The specific name of the asset within the leaf module.
	*
	* @param ReferencingPath  Folder path of the asset that will contain the reference.  A definition in the same
	* module, or in one enclosing it, is always in scope and needs no access specifier to be named; anything else is a
	* cross-branch reference and every module on the target's path must include a specifier (i.e. be <public>).  If
	* an empty string is provided, it is assumed to be a cross-branch reference, following the strict specifier rules.
	*
	* @return A CUTF8String containing the formatted Verse declaration(e.g., "(ModulePath:)AssetName").
	* Returns an empty string if the path is invalid, the asset is missing, or validation fails.
	*/
	SOLARIS_API const uLang::CUTF8String FindVerseAssetDecl(const EAccessLevel& RequiredAccessLevel, EAssetDeclKind Kind, const FString& FolderPath, const FString& AssetName, const FString& ReferencingPath) const;
	SOLARIS_API const uLang::CUTF8String FindVerseAssetDecl(const EAccessLevel& RequiredAccessLevel, EAssetDeclKind Kind, const FSoftObjectPath& SoftObjectPath, const FString& ReferencingPath) const;
	inline const uLang::CUTF8String FindVerseAssetDecl(const EAccessLevel& RequiredAccessLevel, EAssetDeclKind Kind, const FString& ObjectPathString, const FString& ReferencingPath) const
	{
		return FindVerseAssetDecl(RequiredAccessLevel, Kind, FSoftObjectPath(ObjectPathString), ReferencingPath);
	}

	// Copies parents from another mount point into the submodule ModuleName, which stands in for that mount point, and routes their
	// package lookups there.  A taken module name, or an invalid or taken asset name, leaves the children declaring every parameter.
	void AddExternalParentAssets(const FString& ModuleName, TArray<FModuleAsset>&& ExternalParents);

	// Whether an asset of PackageName was copied in by AddExternalParentAssets.  Copies are reflected as parentless base classes.
	bool IsExternalParentPackage(FName PackageName) const
	{
		return ExternalParentFolders.Contains(PackageName);
	}

	// Whether FindVerseAssetDecl may resolve references at all, per Valkyrie.EnableVerseRelativeAssetRemapping
	bool IsRelativeAssetRemappingEnabled() const;

	// Whether a child of ChildAccessLevel may inherit from a copied parent: any child under the access hack, otherwise only a <scoped>
	// one, as an <epic_internal> or <public> child would narrow its inherited parameters to the <scoped> copy's package scope
	bool CanInheritExternalParent(EAccessLevel ChildAccessLevel) const
	{
		return CanHackPublicAccess() || ChildAccessLevel == EAccessLevel::Scoped;
	}

	// TODO: This is a hack until module access is resolved.
	SOLARIS_API bool CanHackPublicAccess() const;

	const uLang::CUTF8String& PackageVersePath;
	const uLang::TSet<uLang::CUTF8String>& ReservedWords;
	// Words that can't name a generated definition: ReservedWords without those only reserved in a later Verse version
	const uLang::TSet<uLang::CUTF8String>& DefinitionReservedWords;

	TSet<uLang::CUTF8String>& UsingPaths;
	TSet<uLang::CUTF8String>& DependencyPackages;

	// Fortnite version the project was uploaded at, used to gate asset reflection behavior changes
	const uint32 VerseUploadedAtFNVersion;

	// Mount point (the first path segment, e.g. "MyPlugin") shared by every asset in this root module.  The module tree
	// omits the mount point, and a path under any other mount point must not be resolved against this module's tree.
	const FString MountPoint;

	// Package name of each parent copied in from another mount point, to the folder of the submodule standing in for it
	TMap<FName, FString> ExternalParentFolders;
};

} // namespace Verse::AssetReflection

// Helper serialization methods
namespace uLang
{
inline CUTF8StringBuilder& operator << (CUTF8StringBuilder& Builder, const UTF8Char Value)
{
	return Builder.Append(Value);
}

inline CUTF8StringBuilder& operator << (CUTF8StringBuilder& Builder, const UTF8Char* Value)
{
	return Builder.Append(CUTF8StringView((const char*)Value));
}

inline CUTF8StringBuilder& operator << (CUTF8StringBuilder& Builder, const CUTF8StringView& Value)
{
	return Builder.Append(Value);
}

inline CUTF8StringBuilder& operator << (CUTF8StringBuilder& Builder, const char Value)
{
	return Builder.Append((UTF8CHAR)Value);
}

inline CUTF8StringBuilder& operator << (CUTF8StringBuilder& Builder, const char* Value)
{
	return Builder.Append(uLang::CUTF8StringView(Value));
}

inline CUTF8StringBuilder& operator << (CUTF8StringBuilder& Builder, const FString& Value)
{
	return Builder.Append(TCHAR_TO_UTF8(*Value));
}

inline CUTF8StringBuilder& operator << (CUTF8StringBuilder& Builder, const TCHAR* Value)
{
	return Builder.Append(TCHAR_TO_UTF8(Value));
}
} // namespace uLang

namespace Verse::Formatting
{
	using EAccessLevel = Verse::AssetReflection::EAccessLevel;
	using ESuffix = Verse::AssetReflection::ESuffix;

	template<typename PackageVersePathType>
	struct TAccess
	{
		TAccess(EAccessLevel InAccessLevel, PackageVersePathType InPackageVersePath)
			: AccessLevel(InAccessLevel)
			, PackageVersePath(InPackageVersePath)
		{
		}

		EAccessLevel AccessLevel;
		PackageVersePathType PackageVersePath;

		template <typename CharType>
		friend inline TStringBuilderBase<CharType>& operator<<(TStringBuilderBase<CharType>& Builder, const TAccess& Value)
		{
			uLang::CUTF8String Text = GetAccessSpecifier(Value.AccessLevel, Value.PackageVersePath);
			return Builder << (const UTF8CHAR*)Text.AsUTF8();
		}

		friend inline uLang::CUTF8StringBuilder& operator<<(uLang::CUTF8StringBuilder& Builder, const TAccess& Value)
		{
			uLang::CUTF8String Text = GetAccessSpecifier(Value.AccessLevel, Value.PackageVersePath);
			return Builder << Text;
		}
	};

	template<typename NameType, typename PathType = NameType>
	struct TId
	{
		TId(NameType InName, ESuffix InSuffix = ESuffix::None)
			: Name(InName)
			, Suffix(InSuffix)
		{
		}

		TId(PathType InPath, NameType InName, ESuffix InSuffix = ESuffix::None)
			: Path(InPath)
			, Name(InName)
			, Suffix(InSuffix)
		{
		}

		TOptional<PathType> Path;
		NameType Name;
		const ESuffix Suffix;

		template <typename CharType>
		friend inline TStringBuilderBase<CharType>& operator<<(TStringBuilderBase<CharType>& Builder, const TId& Value)
		{
			check(Value.Name != nullptr && Value.Name[0] != 0);
			if (Value.Path.IsSet())
			{
				Builder << '(' << Value.Path.GetValue() << ":)";
			}
			Builder << Value.Name << Verse::AssetReflection::ToString(Value.Suffix);
			return Builder;
		}

		friend inline uLang::CUTF8StringBuilder& operator<<(uLang::CUTF8StringBuilder& Builder, const TId& Value)
		{
			check(Value.Name != nullptr && Value.Name[0] != 0);
			if (Value.Path.IsSet())
			{
				Builder << '(' << Value.Path.GetValue() << ":)";
			}
			Builder << Value.Name << Verse::AssetReflection::ToString(Value.Suffix);
			return Builder;
		}
	};

	template<typename AssetTypeType, typename AssetPathType>
	struct TMakeAsset
	{
		TMakeAsset(AssetTypeType InAssetType, AssetPathType InAssetPath)
			: AssetType(InAssetType)
			, AssetPath(InAssetPath)
		{
		}

		AssetTypeType AssetType;
		AssetPathType AssetPath;

		template <typename CharType>
		friend inline TStringBuilderBase<CharType>& operator<<(TStringBuilderBase<CharType>& Builder, const TMakeAsset& Value)
		{
			return Builder << "MakeAsset(" << Value.AssetType << ", \"" << Value.AssetPath << "\")";
		}

		friend inline uLang::CUTF8StringBuilder& operator<<(uLang::CUTF8StringBuilder& Builder, const TMakeAsset& Value)
		{
			return Builder << "MakeAsset(" << Value.AssetType << ", \"" << Value.AssetPath << "\")";
		}
	};

} // namespace Verse::Formatting

namespace Verse::AssetReflection
{

inline auto FAssetType::ClassIdFmt() const
{
	using namespace Verse::Formatting;
	return TId(ClassDesc.VerseModulePath, ClassDesc.VerseScopeName);
}

inline auto FAssetType::PublifiedClassIdFmt() const
{
	using namespace Verse::Formatting;
	return TId(PublifiedClassDesc.VerseModulePath, PublifiedClassDesc.VerseScopeName);
}

inline auto FInstancedAssetReflectionInput::AccessFmt(EAccessLevel AccessLevel) const
{
	using namespace Verse::Formatting;
	return TAccess(AccessLevel, *PackageVersePath);
}

inline auto FInstancedAssetReflectionInput::AccessFmt() const
{
	return AccessFmt(Asset.GetAccessLevel());
}

} // namespace Verse::AssetReflection
#endif // WITH_VERSE_COMPILER || defined(__INTELLISENSE__)
