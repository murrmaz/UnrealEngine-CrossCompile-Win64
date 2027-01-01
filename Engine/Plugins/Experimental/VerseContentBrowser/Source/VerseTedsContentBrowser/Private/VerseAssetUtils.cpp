// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "VerseAssetUtils.h"

#include "AssetDefinition.h"
#include "AssetDefinitionRegistry.h"
#include "ContentBrowserAssetDataCore.h"
#include "ContentBrowserAssetDataPayload.h"
#include "DataStorage/Features.h"
#include "Editor.h"
#include "IAssetTools.h"
#include "DataStorage/MapKey.h"
#include "Elements/Columns/TedsTypeInfoColumns.h"
#include "Elements/Columns/TypedElementTypeInfoColumns.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"
#include "TedsAssetDataColumns.h"
#include "Misc/VersePath.h"
#include "TedsVersePathAccess.h"
#include "UObject/Class.h"
#include "TedsVersePathRegistry.h"
#include "VerseFields/VerseFieldsAPI.h"
#include "VersePathKinds.h"
#include "VerseContentSource.h"
#include "VerseExtraItems.h"
#include "VerseSyntax.h"
#include "VerseVM/VVMVerseClass.h"

namespace VerseContentBrowser::Private
{
	/** Returns the asset row which TedsAssetData links to the type info row of VersePathRow, or InvalidRowHandle */
	static UE::Editor::DataStorage::RowHandle FindTypeAssetRow(
		const UE::Editor::DataStorage::ICoreProvider& Storage,
		UE::Editor::DataStorage::RowHandle VersePathRow)
	{
		using namespace UE::Editor::DataStorage;

		const RelationTypeHandle VerseTypeAssetRelation = Storage.FindRelationType(UE::Editor::AssetData::VerseTypeAssetRelationName);
		if (!Storage.IsValidRelationType(VerseTypeAssetRelation))
		{
			return InvalidRowHandle;
		}

		const RowHandle TypeInfoRow = GetVersePathTypeInfoRow(Storage, VersePathRow).GetValueOr(FTedsRowHandle{});
		if (!Storage.IsRowAvailable(TypeInfoRow))
		{
			return InvalidRowHandle;
		}

		const RowHandle AssetRow = Storage.GetRelationObject(VerseTypeAssetRelation, TypeInfoRow);
		return Storage.IsRowAvailable(AssetRow) ? AssetRow : InvalidRowHandle;
	}
} // namespace VerseContentBrowser::Private

UE::Editor::DataStorage::RowHandle VerseContentBrowser::FindVerseAssetRow(
	const UE::Editor::DataStorage::ICoreProvider& Storage,
	UE::Editor::DataStorage::RowHandle VersePathRow)
{
	using namespace UE::Editor::DataStorage;

	// A field row reaches its asset through the value row of its module-level constant, and a class or interface row
	// through its type info row. The kind of the row picks the relation, because a value row keeps its link to a field row
	// which a recompile changed into a class, until the old value object is destroyed
	if (GetVersePathKind(Storage, VersePathRow).GetValueOr(UE::Editor::DataStorage::EVersePathKind::Undetermined) == UE::Editor::DataStorage::EVersePathKind::Field)
	{
		return FindFieldAssetRow(Storage, VersePathRow);
	}

	const RowHandle AssetRow = Private::FindTypeAssetRow(Storage, VersePathRow);
	if (Storage.IsRowAvailable(AssetRow))
	{
		return AssetRow;
	}
	// A class such as SM_Chair has no asset of its own: TedsAssetData links the asset to its hidden generated base SM_Chair_reflected.
	// The shown class takes the asset of that base
	const RowHandle SuperClassRow = GetVersePathSuperClassRow(Storage, VersePathRow).GetValueOr(FTedsRowHandle{});
	return Storage.IsRowAvailable(SuperClassRow) && !IsShownVersePathRow(Storage, SuperClassRow)
		? Private::FindTypeAssetRow(Storage, SuperClassRow)
		: InvalidRowHandle;
}

UE::Editor::DataStorage::RowHandle VerseContentBrowser::FindFieldAssetRow(
	const UE::Editor::DataStorage::ICoreProvider& Storage,
	UE::Editor::DataStorage::RowHandle FieldRow)
{
	using namespace UE::Editor::DataStorage;

	const RelationTypeHandle VerseTypeAssetRelation = Storage.FindRelationType(UE::Editor::AssetData::VerseTypeAssetRelationName);
	const RelationTypeHandle FieldValueOfRelation = UE::EntityEditor::VerseFields::FindFieldValueOfRelationType(Storage);
	if (!Storage.IsValidRelationType(VerseTypeAssetRelation)
		|| !Storage.IsValidRelationType(FieldValueOfRelation)
		|| !Storage.IsRowAvailable(FieldRow))
	{
		return InvalidRowHandle;
	}

	RowHandle AssetRow = InvalidRowHandle;
	Storage.ForEachRelationSubject(FieldValueOfRelation, FieldRow, [&Storage, VerseTypeAssetRelation, &AssetRow](RowHandle ValueRow)
	{
		const RowHandle ValueAssetRow = Storage.GetRelationObject(VerseTypeAssetRelation, ValueRow);
		if (Storage.IsRowAvailable(ValueAssetRow))
		{
			AssetRow = ValueAssetRow;
		}
	});
	return AssetRow;
}

FName VerseContentBrowser::GetContentSourceName()
{
	return FVerseContentSource::ContentSourceName;
}

UE::Editor::DataStorage::RowHandle VerseContentBrowser::FindItemAssetRow(
	const UE::Editor::DataStorage::ICoreProvider& Storage,
	UE::Editor::DataStorage::RowHandle Row)
{
	using namespace UE::Editor::DataStorage;

	const FVerseExtraAssetColumn* ExtraAsset = Storage.GetColumn<FVerseExtraAssetColumn>(Row);
	const RowHandle AssetRow = ExtraAsset ? ExtraAsset->AssetRow : FindVerseAssetRow(Storage, Row);
	return Storage.IsRowAssigned(AssetRow) ? AssetRow : InvalidRowHandle;
}

FAssetData VerseContentBrowser::FindVerseAssetData(
	const UE::Editor::DataStorage::ICoreProvider& Storage,
	UE::Editor::DataStorage::RowHandle VersePathRow)
{
	if (const FVerseExtraAssetColumn* ExtraAsset = Storage.GetColumn<FVerseExtraAssetColumn>(VersePathRow))
	{
		return ExtraAsset->AssetData;
	}
	const UE::Editor::DataStorage::RowHandle AssetRow = FindVerseAssetRow(Storage, VersePathRow);
	const FAssetDataColumn_Experimental* AssetDataColumn =
		Storage.IsRowAvailable(AssetRow) ? Storage.GetColumn<FAssetDataColumn_Experimental>(AssetRow) : nullptr;
	return AssetDataColumn ? AssetDataColumn->AssetData : FAssetData();
}

namespace VerseContentBrowser::Private
{
	/** The most type info rows which FindVerseTypeRow walks up from the class of a value object to a class with a Verse path */
	constexpr int32 MaxTypeInfoDepth = 64;

	/** The most Verse super classes which FindShownClassRow walks up, so a cycle of the super class relation ends the walk */
	constexpr int32 MaxSuperClassDepth = 64;

	/** Returns the Verse path row of the class of a TedsTypeInfo row, or InvalidRowHandle for a class with no Verse path */
	static UE::Editor::DataStorage::RowHandle FindTypeInfoVersePathRow(
		const UE::Editor::DataStorage::ICoreProvider& Storage,
		UE::Editor::DataStorage::RowHandle TypeInfoRow)
	{
		using namespace UE::Editor::DataStorage;

		const FTypeInfoVersePathColumn* VersePathColumn = Storage.GetColumn<FTypeInfoVersePathColumn>(TypeInfoRow);
		const FString VersePath = VersePathColumn ? VersePathColumn->VersePath.ToString() : FString();
		if (VersePath.IsEmpty())
		{
			return InvalidRowHandle;
		}
		const RowHandle VersePathRow = Storage.LookupMappedRow(GetVersePathRootMapping().Key, FMapKey(NormalizeVersePathForLookup(VersePath)));
		return Storage.IsRowAvailable(VersePathRow) ? VersePathRow : InvalidRowHandle;
	}

	/** Returns the TedsTypeInfo row of the super class of the class of TypeInfoRow, or InvalidRowHandle for a class with no super class */
	static UE::Editor::DataStorage::RowHandle FindSuperClassTypeInfoRow(
		const UE::Editor::DataStorage::ICoreProvider& Storage,
		UE::Editor::DataStorage::RelationTypeHandle TypeInheritsFromRelation,
		UE::Editor::DataStorage::RowHandle TypeInfoRow)
	{
		using namespace UE::Editor::DataStorage;

		// The relation also links a class to each interface which it implements, so only the parent with no interface tag is the super class
		RowHandle SuperClassRow = InvalidRowHandle;
		Storage.ForEachRelationObject(TypeInheritsFromRelation, TypeInfoRow, [&Storage, &SuperClassRow](RowHandle ParentRow)
		{
			if (SuperClassRow == InvalidRowHandle && !Storage.HasColumns<FTypeInfoInterfaceTag>(ParentRow))
			{
				SuperClassRow = ParentRow;
			}
		});
		return SuperClassRow;
	}

	/** Returns the first of ClassRow and its super classes which IsShownVersePathRow shows, else InvalidRowHandle */
	static UE::Editor::DataStorage::RowHandle FindShownClassRow(
		const UE::Editor::DataStorage::ICoreProvider& Storage,
		UE::Editor::DataStorage::RowHandle ClassRow)
	{
		using namespace UE::Editor::DataStorage;

		for (int32 Depth = 0; Storage.IsRowAvailable(ClassRow) && Depth < MaxSuperClassDepth; ++Depth)
		{
			if (IsShownVersePathRow(Storage, ClassRow))
			{
				return ClassRow;
			}
			ClassRow = GetVersePathSuperClassRow(Storage, ClassRow).GetValueOr(FTedsRowHandle{});
		}
		return InvalidRowHandle;
	}
} // namespace VerseContentBrowser::Private

FString VerseContentBrowser::GetItemVersePath(const UE::Editor::DataStorage::ICoreProvider& Storage, UE::Editor::DataStorage::RowHandle Row)
{
	if (const FVerseExtraItemColumn* ExtraItem = Storage.GetColumn<FVerseExtraItemColumn>(Row))
	{
		return ExtraItem->VersePath;
	}
	// GetVersePathStringForRow only reads the rows, but takes a mutable storage
	return UE::Editor::DataStorage::GetVersePathStringForRow(const_cast<UE::Editor::DataStorage::ICoreProvider&>(Storage), Row).GetValueOr(FString());
}

bool VerseContentBrowser::IsAtOrBelowVersePath(FStringView Path, FStringView Prefix)
{
	Path = TrimVersePathEnd(Path);
	Prefix = TrimVersePathEnd(Prefix);
	if (Prefix.IsEmpty() || Path.Len() < Prefix.Len() || (Path.Len() > Prefix.Len() && Path[Prefix.Len()] != TEXT('/')))
	{
		return false;
	}
	int32 DomainEnd = INDEX_NONE;
	Prefix.RightChop(1).FindChar(TEXT('/'), DomainEnd);
	const int32 DomainLen = DomainEnd == INDEX_NONE ? Prefix.Len() : DomainEnd + 1;
	return Path.Left(DomainLen).Equals(Prefix.Left(DomainLen), ESearchCase::IgnoreCase)
		&& Path.Mid(DomainLen, Prefix.Len() - DomainLen).Equals(Prefix.RightChop(DomainLen), ESearchCase::CaseSensitive);
}

bool VerseContentBrowser::IsSameVersePath(FStringView A, FStringView B)
{
	return IsAtOrBelowVersePath(A, B) && IsAtOrBelowVersePath(B, A);
}

FStringView VerseContentBrowser::TrimVersePathEnd(FStringView VersePath)
{
	VersePath.TrimEndInline();
	if (VersePath.EndsWith(TEXT('/')))
	{
		VersePath.LeftChopInline(1);
	}
	return VersePath;
}

bool VerseContentBrowser::IsVerseFolder(const UE::Editor::DataStorage::ICoreProvider& Storage, UE::Editor::DataStorage::RowHandle Row)
{
	if (Storage.HasColumns<FVerseVirtualModuleTag>(Row))
	{
		return true;
	}
	const Syntax::EShownKind Kind = Syntax::FindShownKind(Storage, Row);
	return Kind == Syntax::EShownKind::Domain || Kind == Syntax::EShownKind::Module;
}

FString VerseContentBrowser::GetVersePathNameString(const UE::Editor::DataStorage::ICoreProvider& DataStorage, UE::Editor::DataStorage::RowHandle Row)
{
	if (const FVerseExtraItemColumn* ExtraItem = DataStorage.GetColumn<FVerseExtraItemColumn>(Row))
	{
		return ExtraItem->Name;
	}
	const TValueOrError<FName, UE::UnifiedError::FError> Name = UE::Editor::DataStorage::GetVersePathName(DataStorage, Row);
	return Name.HasValue() ? Name.GetValue().ToString() : FString();
}

void VerseContentBrowser::OpenAssetEditorForRows(TConstArrayView<UE::Editor::DataStorage::RowHandle> VersePathRows)
{
	using namespace UE::Editor::DataStorage;

	if (const ICoreProvider* Storage = GetDataStorageFeature<ICoreProvider>(StorageFeatureName))
	{
		OpenAssetEditors(FindVerseAssetDataForRows(*Storage, VersePathRows));
	}
}

TArray<FAssetData> VerseContentBrowser::FindVerseAssetDataForRows(
	const UE::Editor::DataStorage::ICoreProvider& Storage,
	TConstArrayView<UE::Editor::DataStorage::RowHandle> VersePathRows)
{
	TArray<FAssetData> Assets;
	for (const UE::Editor::DataStorage::RowHandle VersePathRow : VersePathRows)
	{
		FAssetData AssetData = Storage.IsRowAssigned(VersePathRow) ? FindVerseAssetData(Storage, VersePathRow) : FAssetData();
		if (AssetData.IsValid())
		{
			Assets.Add(MoveTemp(AssetData));
		}
	}
	return Assets;
}

void VerseContentBrowser::OpenAssetEditors(TConstArrayView<FAssetData> Assets)
{
	if (!GEditor || Assets.IsEmpty())
	{
		return;
	}

	// The assets open as the Open of the Content Browser opens them: together for each asset type, and read-only when they cannot be
	// edited
	IAssetTools* AssetTools = &IAssetTools::Get();
	TArray<TSharedRef<const FContentBrowserAssetFileItemDataPayload>> EditPayloads;
	TArray<TSharedRef<const FContentBrowserAssetFileItemDataPayload>> ViewPayloads;
	for (const FAssetData& AssetData : Assets)
	{
		const TSharedRef<const FContentBrowserAssetFileItemDataPayload> Payload =
			MakeShared<const FContentBrowserAssetFileItemDataPayload>(AssetData);
		if (ContentBrowserAssetData::CanEditAssetFileItem(AssetTools, *Payload, /*OutErrorMsg=*/ nullptr))
		{
			EditPayloads.Add(Payload);
		}
		else if (ContentBrowserAssetData::CanViewAssetFileItem(AssetTools, *Payload, /*OutErrorMsg=*/ nullptr))
		{
			ViewPayloads.Add(Payload);
		}
	}
	ContentBrowserAssetData::EditAssetFileItems(EditPayloads);
	ContentBrowserAssetData::ViewAssetFileItems(ViewPayloads);
}

FSlateColor VerseContentBrowser::FindVerseAssetColor(
	const UE::Editor::DataStorage::ICoreProvider& Storage,
	UE::Editor::DataStorage::RowHandle VersePathRow)
{
	const FAssetData AssetData = FindVerseAssetData(Storage, VersePathRow);
	const UAssetDefinitionRegistry* Registry = AssetData.IsValid() ? UAssetDefinitionRegistry::Get() : nullptr;
	const UAssetDefinition* AssetDefinition = Registry ? Registry->GetAssetDefinitionForAsset(AssetData) : nullptr;
	return AssetDefinition ? FSlateColor(AssetDefinition->GetAssetColor()) : FSlateColor::UseForeground();
}

bool VerseContentBrowser::IsShownVersePathRow(const UE::Editor::DataStorage::ICoreProvider& Storage, UE::Editor::DataStorage::RowHandle Row)
{
	using namespace UE::Editor::DataStorage;

	const UE::Editor::DataStorage::EVersePathKind Kind = GetVersePathKind(Storage, Row).GetValueOr(UE::Editor::DataStorage::EVersePathKind::Undetermined);
	// The view shows no function and no alias
	if (Kind == UE::Editor::DataStorage::EVersePathKind::Function || Kind == UE::Editor::DataStorage::EVersePathKind::Alias)
	{
		return false;
	}
	if (Kind == UE::Editor::DataStorage::EVersePathKind::Field)
	{
		// A field with no Verse asset is hidden, such as a color of /Verse.org/Colors/NamedColors written in Verse code
		return Storage.IsRowAvailable(FindFieldAssetRow(Storage, Row));
	}
	if (Kind != UE::Editor::DataStorage::EVersePathKind::Class)
	{
		return true;
	}

	// The generated base of the class made for an asset, such as M_Layer_reflected below M_Layer, is hidden, as in the Verse Class
	// Editor. That base is a Verse asset type with the asset of the class, an internal constructor and a super class without that
	// asset, such as material. A Blueprint class, such as the class of an entity prefab, has no Verse asset tag, so it shows
	const RowHandle TypeInfoRow = GetVersePathTypeInfoRow(Storage, Row).GetValueOr(FTedsRowHandle{});
	if (!Storage.IsRowAvailable(TypeInfoRow) || !Storage.HasColumns<FVerseAssetTag>(TypeInfoRow))
	{
		return true;
	}
	const RowHandle AssetRow = Private::FindTypeAssetRow(Storage, Row);
	// FindVersePathAccess only reads the row, but takes a mutable storage
	const TOptional<EVerseAccessLevel> ConstructAccess = FindVersePathAccess(const_cast<ICoreProvider&>(Storage), Row, EVersePathAccessSetting::Construct)
		.GetValueOr(TOptional<EVerseAccessLevel>());
	if (!Storage.IsRowAvailable(AssetRow) || ConstructAccess != EVerseAccessLevel::Internal)
	{
		return true;
	}
	const RowHandle SuperClassRow = GetVersePathSuperClassRow(Storage, Row).GetValueOr(FTedsRowHandle{});
	return Storage.IsRowAvailable(SuperClassRow) && Private::FindTypeAssetRow(Storage, SuperClassRow) == AssetRow;
}

UE::Editor::DataStorage::RowHandle VerseContentBrowser::FindVerseTypeRow(
	const UE::Editor::DataStorage::ICoreProvider& Storage,
	UE::Editor::DataStorage::RowHandle VersePathRow)
{
	using namespace UE::Editor::DataStorage;

	const UE::Editor::DataStorage::EVersePathKind Kind = GetVersePathKind(Storage, VersePathRow).GetValueOr(UE::Editor::DataStorage::EVersePathKind::Undetermined);
	if (Kind == UE::Editor::DataStorage::EVersePathKind::Class || Kind == UE::Editor::DataStorage::EVersePathKind::Interface)
	{
		return Private::FindShownClassRow(Storage, GetVersePathSuperClassRow(Storage, VersePathRow).GetValueOr(FTedsRowHandle{}));
	}
	if (Kind != UE::Editor::DataStorage::EVersePathKind::Field)
	{
		return InvalidRowHandle;
	}

	// The registry keeps no type for a field, so the type is the Verse class of its value object, found through the type info row of
	// the value row. Each step reads TEDS data only, because the Type column sorts on worker threads. A class made for one asset is
	// not shown, so the walk up the super classes reaches the asset type, such as texture
	return FindVerseTypeRowOfTypeInfo(Storage, FindFieldValueTypeInfoRow(Storage, VersePathRow));
}

UE::Editor::DataStorage::RowHandle VerseContentBrowser::FindFieldValueTypeInfoRow(
	const UE::Editor::DataStorage::ICoreProvider& Storage,
	UE::Editor::DataStorage::RowHandle VersePathRow)
{
	using namespace UE::Editor::DataStorage;

	const RelationTypeHandle FieldValueOfRelation = UE::EntityEditor::VerseFields::FindFieldValueOfRelationType(Storage);
	const RelationTypeHandle TypeInheritsFromRelation = Storage.FindRelationType(UE::Editor::DataStorage::TypeInfo::TypeInheritsFromRelationName);
	if (!Storage.IsValidRelationType(FieldValueOfRelation) || !Storage.IsValidRelationType(TypeInheritsFromRelation))
	{
		return InvalidRowHandle;
	}
	// During a recompile a field can have an old and a new value for a moment, so the type can come from the new value while
	// FindFieldAssetRow gives the asset of the old one. The old value goes with its object, and the type and the asset match again
	RowHandle TypeInfoRow = InvalidRowHandle;
	Storage.ForEachRelationSubject(FieldValueOfRelation, VersePathRow, [&Storage, TypeInheritsFromRelation, &TypeInfoRow](RowHandle ValueRow)
	{
		const RowHandle ValueTypeInfoRow = Storage.GetRelationObject(TypeInheritsFromRelation, ValueRow);
		if (Storage.IsRowAvailable(ValueTypeInfoRow))
		{
			TypeInfoRow = ValueTypeInfoRow;
		}
	});
	return TypeInfoRow;
}

UE::Editor::DataStorage::RowHandle VerseContentBrowser::FindVerseTypeRowOfTypeInfo(
	const UE::Editor::DataStorage::ICoreProvider& Storage,
	UE::Editor::DataStorage::RowHandle TypeInfoRow)
{
	using namespace UE::Editor::DataStorage;

	const RelationTypeHandle TypeInheritsFromRelation = Storage.FindRelationType(UE::Editor::DataStorage::TypeInfo::TypeInheritsFromRelationName);
	if (!Storage.IsValidRelationType(TypeInheritsFromRelation))
	{
		return InvalidRowHandle;
	}
	// A class with no Verse path, such as a native class, gives the Verse path of its first super class with one
	RowHandle ClassRow = InvalidRowHandle;
	for (int32 Depth = 0; Storage.IsRowAvailable(TypeInfoRow) && Depth < Private::MaxTypeInfoDepth; ++Depth)
	{
		ClassRow = Private::FindTypeInfoVersePathRow(Storage, TypeInfoRow);
		if (Storage.IsRowAvailable(ClassRow))
		{
			break;
		}
		TypeInfoRow = Private::FindSuperClassTypeInfoRow(Storage, TypeInheritsFromRelation, TypeInfoRow);
	}
	return Private::FindShownClassRow(Storage, ClassRow);
}

FText VerseContentBrowser::GetVersePathTypeText(
	const UE::Editor::DataStorage::ICoreProvider& Storage,
	UE::Editor::DataStorage::RowHandle VersePathRow)
{
	using namespace UE::Editor::DataStorage;

	if (const FVerseExtraAssetColumn* ExtraAsset = Storage.GetColumn<FVerseExtraAssetColumn>(VersePathRow))
	{
		return ExtraAsset->TypeText;
	}
	// No Verse module exists at the path of a virtual module, so it takes the kind word of a module
	if (Storage.HasColumns<FVerseVirtualModuleTag>(VersePathRow))
	{
		return FText::AsCultureInvariant(Syntax::GetKindWord(Syntax::EShownKind::Module));
	}
	if (const TValueOrError<FName, UE::UnifiedError::FError> TypeName = GetVersePathName(Storage, FindVerseTypeRow(Storage, VersePathRow));
		TypeName.HasValue())
	{
		return FText::FromName(TypeName.GetValue());
	}
	return GetVersePathKindText(Storage, VersePathRow);
}

TArray<FString> VerseContentBrowser::FindVerseSpecifiers(
	UE::Editor::DataStorage::ICoreProvider& Storage,
	UE::Editor::DataStorage::RowHandle VersePathRow)
{
	using namespace UE::Editor::DataStorage;

	TArray<FString> Specifiers;
	if (const TValueOrError<EVerseAccessLevel, UE::UnifiedError::FError> Access = GetVersePathAccess(Storage, VersePathRow, EVersePathAccessSetting::Read);
		Access.HasValue())
	{
		Specifiers.Add(Syntax::GetAccessLevelWord(Access.GetValue()));
	}
	for (const Syntax::FFlagSpecifier& FlagSpecifier : Syntax::FlagSpecifiers)
	{
		if (HasVersePathFlag(Storage, VersePathRow, FlagSpecifier.Flag).GetValueOr(false))
		{
			Specifiers.Emplace(FlagSpecifier.Word);
		}
	}
	const RowHandle TypeInfoRow = GetVersePathTypeInfoRow(Storage, VersePathRow).GetValueOr(FTedsRowHandle{});
	const FTypedElementClassTypeInfoColumn* TypeInfoColumn = Storage.IsRowAvailable(TypeInfoRow)
		? Storage.GetColumn<FTypedElementClassTypeInfoColumn>(TypeInfoRow)
		: nullptr;
	if (const UVerseClass* VerseClass = TypeInfoColumn ? Cast<UVerseClass>(TypeInfoColumn->TypeInfo.Get()) : nullptr)
	{
		if (VerseClass->IsConcrete())
		{
			Specifiers.Emplace(Syntax::ConcreteSpecifier);
		}
		if (VerseClass->IsCastable())
		{
			Specifiers.Emplace(Syntax::CastableSpecifier);
		}
		if (VerseClass->IsNativeBound())
		{
			Specifiers.Emplace(Syntax::NativeSpecifier);
		}
		if (VerseClass->IsFinalSuper())
		{
			Specifiers.Emplace(Syntax::FinalSuperSpecifier);
		}
	}
	return Specifiers;
}

FString VerseContentBrowser::MakeVerseSpecifiersText(
	UE::Editor::DataStorage::ICoreProvider& Storage,
	UE::Editor::DataStorage::RowHandle VersePathRow)
{
	using namespace UE::Editor::DataStorage;

	const FString ScopedWord = Syntax::GetAccessLevelWord(EVerseAccessLevel::Scoped);
	TArray<FString> Specifiers = FindVerseSpecifiers(Storage, VersePathRow);
	for (FString& Specifier : Specifiers)
	{
		if (Specifier == ScopedWord)
		{
			// The paths of the modules with access, as the Verse compiler writes them: "scoped{/a, /b}"
			const TArray<FString> GrantPaths = GetVersePathAccessGrants(Storage, VersePathRow, EVersePathAccessSetting::Read).GetValueOr(TArray<FString>());
			Specifier += FString::Printf(TEXT("{%s}"), *FString::Join(GrantPaths, TEXT(", ")));
		}
		Specifier = Syntax::MakeSpecifierText(Specifier);
	}
	return FString::Join(Specifiers, TEXT(" "));
}
