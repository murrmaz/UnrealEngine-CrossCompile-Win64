// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "DNA3PerPlatformEnumCustomization.h"

#include "DNA3Asset.h"
#include "RL5Configuration.h"
#include "RL5Settings.h"

#include "DetailLayoutBuilder.h"
#include "DetailWidgetRow.h"
#include "IDetailChildrenBuilder.h"
#include "IDetailCustomNodeBuilder.h"
#include "PerPlatformPropertyCustomization.h"
#include "PropertyHandle.h"
#include "ScopedTransaction.h"
#include "UObject/Class.h"
#include "UObject/PerPlatformProperties.h"
#include "UObject/UnrealType.h"
#include "Widgets/Input/SComboBox.h"
#include "Widgets/SNullWidget.h"
#include "Widgets/Text/STextBlock.h"

#define LOCTEXT_NAMESPACE "DNA3PerPlatformEnumCustomization"

namespace UE::DNA3Editor::Private
{
	// The index among the map's children of PlatformGroupName's entry; INDEX_NONE where it has none.
	int32 FindPlatformEntry(const IPropertyHandle& MapHandle, FName PlatformGroupName)
	{
		uint32 NumChildren = 0;
		MapHandle.GetNumChildren(NumChildren);
		for (uint32 Child = 0; Child < NumChildren; ++Child)
		{
			const TSharedPtr<IPropertyHandle> Entry = MapHandle.GetChildHandle(Child);
			const TSharedPtr<IPropertyHandle> Key = Entry.IsValid() ? Entry->GetKeyHandle() : nullptr;
			FName KeyName;
			if (Key.IsValid() && Key->GetValue(KeyName) == FPropertyAccess::Success && KeyName == PlatformGroupName)
			{
				return static_cast<int32>(Child);
			}
		}
		return INDEX_NONE;
	}

	// The platforms any of the edited objects holds a value for.
	TArray<FName> PlatformOverrideNames(TSharedRef<IPropertyHandle> StructHandle)
	{
		TArray<FName> Names;
		const TSharedPtr<IPropertyHandle> MapHandle = StructHandle->GetChildHandle(GET_MEMBER_NAME_CHECKED(FPerPlatformInt, PerPlatform));
		TArray<const void*> RawData;
		if (MapHandle.IsValid())
		{
			MapHandle->AccessRawData(RawData);
		}
		for (const void* Data : RawData)
		{
			if (Data != nullptr)
			{
				for (const TPair<FName, int32>& Entry : *static_cast<const TMap<FName, int32>*>(Data))
				{
					Names.AddUnique(Entry.Key);
				}
			}
		}
		return Names;
	}

	using FChoiceList = TArray<TSharedPtr<FDNA3PerPlatformChoice>>;

	// The choice name of Held; its number where no choice holds it.
	FText NameOf(const FChoiceList& Choices, int32 Held)
	{
		const TSharedPtr<FDNA3PerPlatformChoice>* Found = Choices.FindByPredicate([Held](const TSharedPtr<FDNA3PerPlatformChoice>& Choice) { return Choice->Value == Held; });
		return Found != nullptr ? (*Found)->Name : FText::AsNumber(Held, &FNumberFormattingOptions::DefaultNoGrouping());
	}

	// The held value's NameOf; "Multiple Values" where the edited objects differ.
	FText ShownTextOf(const FChoiceList& Choices, const IPropertyHandle& Value)
	{
		int32 Held = 0;
		return Value.GetValue(Held) == FPropertyAccess::Success ? NameOf(Choices, Held) : LOCTEXT("MultipleValues", "Multiple Values");
	}

	// The per-platform member Name of the class StructHandle's property is a member of; null where that property is a
	// struct's member or the class holds no such member.
	const FStructProperty* SiblingOf(const IPropertyHandle& StructHandle, FName Name)
	{
		const FProperty* Property = StructHandle.GetProperty();
		const UClass* Owner = Property != nullptr ? Property->GetOwner<UClass>() : nullptr;
		const FStructProperty* Sibling = Owner != nullptr ? FindFProperty<FStructProperty>(Owner, Name) : nullptr;
		return Sibling != nullptr && Sibling->Struct->IsChildOf(FPerPlatformInt::StaticStruct()) ? Sibling : nullptr;
	}

	// Why the dropdown shows Fixed.Value: "Residency Policy is Eager here, so Eviction Policy is Never whatever is stored."
	FText FixedReasonOf(const FDNA3PerPlatformFixedChoice& Fixed, const IPropertyHandle& StructHandle, const FChoiceList& Choices)
	{
		const FStructProperty* Sibling = SiblingOf(StructHandle, Fixed.Property);
		const TArray<FDNA3PerPlatformEnum> Settings = PerPlatformEnums();
		const FDNA3PerPlatformEnum* Setting = Sibling != nullptr ? Settings.FindByPredicate([Sibling](const FDNA3PerPlatformEnum& Entry) { return Entry.Struct == Sibling->Struct; }) : nullptr;
		return FText::Format(LOCTEXT("FixedChoice", "{0} is {1} here, so {2} is {3} whatever is stored."),
			Sibling != nullptr ? Sibling->GetDisplayNameText() : FText::FromName(Fixed.Property),
			Setting != nullptr ? Setting->Enum->GetDisplayNameTextByValue(Fixed.PropertyValue) : FText::AsNumber(Fixed.PropertyValue),
			StructHandle.GetPropertyDisplayName(), NameOf(Choices, Fixed.Value));
	}

	// The dropdown over the integer the property holds for Platform, nothing where it holds none; disabled, showing the
	// fixed value, where FixedChoiceOf fixes it. Choices outlives the combo box: its lambdas hold it.
	TSharedRef<SWidget> MakeChoiceWidget(const TSharedRef<const FChoiceList>& Choices, const TOptional<FDNA3PerPlatformFixedChoice>& FixedChoice, TSharedRef<IPropertyHandle> StructHandle, FName Platform)
	{
		const TSharedPtr<IPropertyHandle> Value = FindPerPlatformValue(StructHandle, Platform);
		if (!Value.IsValid())
		{
			return SNullWidget::NullWidget;
		}
		const auto Fixed = [FixedChoice, StructHandle, Platform]() { return FixedChoiceOf(FixedChoice, StructHandle, Platform); };
		return SNew(SComboBox<TSharedPtr<FDNA3PerPlatformChoice>>)
			.OptionsSource(&Choices.Get())
			.IsEnabled_Lambda([Fixed]() { return !Fixed().IsSet(); })
			.ToolTipText_Lambda([Fixed, FixedChoice, StructHandle, Choices]() { return Fixed().IsSet() ? FixedReasonOf(*FixedChoice, *StructHandle, *Choices) : FText::GetEmpty(); })
			.OnGenerateWidget_Lambda([Choices](TSharedPtr<FDNA3PerPlatformChoice> Choice) -> TSharedRef<SWidget>
			{
				return SNew(STextBlock)
					.Text(Choice.IsValid() ? Choice->Name : FText::GetEmpty())
					.Font(IDetailLayoutBuilder::GetDetailFont());
			})
			.OnSelectionChanged_Lambda([Value](TSharedPtr<FDNA3PerPlatformChoice> Choice, ESelectInfo::Type SelectInfo)
			{
				// A Direct selection is the widget's own, not the user's: it writes nothing.
				if (Choice.IsValid() && SelectInfo != ESelectInfo::Direct)
				{
					Value->SetValue(Choice->Value);
				}
			})
			[
				SNew(STextBlock)
				.Font(IDetailLayoutBuilder::GetDetailFont())
				.Text_Lambda([Choices, Value, Fixed]()
				{
					const TOptional<int32> Held = Fixed();
					return Held.IsSet() ? NameOf(*Choices, *Held) : ShownTextOf(*Choices, *Value);
				})
			];
	}

	class FDNA3PerPlatformEnumCustomization : public IPropertyTypeCustomization
	{
	public:
		explicit FDNA3PerPlatformEnumCustomization(const FDNA3PerPlatformEnum& InSetting)
			: Setting(InSetting)
		{
		}

		// The rows of the per-platform builder name the property; the header adds nothing.
		virtual void CustomizeHeader(TSharedRef<IPropertyHandle> PropertyHandle, FDetailWidgetRow& HeaderRow, IPropertyTypeCustomizationUtils& Utils) override
		{
		}

		virtual void CustomizeChildren(TSharedRef<IPropertyHandle> PropertyHandle, IDetailChildrenBuilder& ChildBuilder, IPropertyTypeCustomizationUtils& Utils) override
		{
			ChildBuilder.AddCustomBuilder(MakePerPlatformChoiceBuilder(PropertyHandle, ChoicesOf(*Setting.Enum),
				TAttribute<bool>::CreateLambda([PropertyHandle]() { return PropertyHandle->IsEditable(); }), Setting.FixedChoice));
		}

	private:
		const FDNA3PerPlatformEnum Setting;
	};
}

TArray<FDNA3PerPlatformChoice> UE::DNA3Editor::ChoicesOf(const UEnum& Enum)
{
	TArray<FDNA3PerPlatformChoice> Choices;
	for (int32 Index = 0; Index < Enum.NumEnums() - 1; ++Index)
	{
		if (!Enum.HasMetaData(TEXT("Hidden"), Index))
		{
			Choices.Add({static_cast<int32>(Enum.GetValueByIndex(Index)), Enum.GetDisplayNameTextByIndex(Index)});
		}
	}
	return Choices;
}

TArray<FDNA3PerPlatformChoice> UE::DNA3Editor::LODChoicesOf(uint32 NumRigLODs)
{
	constexpr int32 LastLOD = 255;
	TArray<FDNA3PerPlatformChoice> Choices;
	const int32 NumNamed = static_cast<int32>(FMath::Min(NumRigLODs, static_cast<uint32>(LastLOD)));
	for (int32 LOD = 0; LOD < NumNamed; ++LOD)
	{
		Choices.Add({LOD, FText::Format(LOCTEXT("LODChoice", "LOD {0}"), FText::AsNumber(LOD))});
	}
	Choices.Add({LastLOD, LOCTEXT("LastLODChoice", "Last LOD")});
	return Choices;
}

TSharedRef<IDetailCustomNodeBuilder> UE::DNA3Editor::MakePerPlatformChoiceBuilder(TSharedRef<IPropertyHandle> StructHandle, TArray<FDNA3PerPlatformChoice> Choices, TAttribute<bool> IsEnabled, TOptional<FDNA3PerPlatformFixedChoice> FixedChoice)
{
	const TSharedRef<Private::FChoiceList> List = MakeShared<Private::FChoiceList>();
	for (FDNA3PerPlatformChoice& Choice : Choices)
	{
		List->Add(MakeShared<FDNA3PerPlatformChoice>(MoveTemp(Choice)));
	}
	FPerPlatformPropertyCustomNodeBuilderArgs Args;
	Args.FilterText = StructHandle->GetPropertyDisplayName();
	Args.OnGenerateNameWidget = FOnGetContent::CreateLambda([StructHandle]() { return StructHandle->CreatePropertyNameWidget(); });
	Args.PlatformOverrideNames = TAttribute<TArray<FName>>::Create(TAttribute<TArray<FName>>::FGetter::CreateLambda([StructHandle]() { return Private::PlatformOverrideNames(StructHandle); }));
	Args.OnAddPlatformOverride = FOnPlatformOverrideAction::CreateLambda([StructHandle](FName Platform) { return AddPlatformOverride(StructHandle, Platform); });
	Args.OnRemovePlatformOverride = FOnPlatformOverrideAction::CreateLambda([StructHandle](FName Platform) { return RemovePlatformOverride(StructHandle, Platform); });
	Args.OnGenerateWidgetForPlatformRow = FOnGenerateWidget::CreateLambda([List = TSharedRef<const Private::FChoiceList>(List), FixedChoice = MoveTemp(FixedChoice), StructHandle](FName Platform)
	{
		return Private::MakeChoiceWidget(List, FixedChoice, StructHandle, Platform);
	});
	Args.IsEnabled = MoveTemp(IsEnabled);
	return MakeShared<FPerPlatformPropertyCustomNodeBuilder>(MoveTemp(Args));
}

TArray<FDNA3PerPlatformEnum> UE::DNA3Editor::PerPlatformEnums()
{
	return {
		{FPerPlatformDNA3CookedContent::StaticStruct(), StaticEnum<EDNA3CookedContent>()},
		{FPerPlatformDNA3ResidencyPolicy::StaticStruct(), StaticEnum<EDNA3ResidencyPolicy>()},
		// The project's settings and an asset name their residency policy alike.
		{FPerPlatformDNA3EvictionPolicy::StaticStruct(), StaticEnum<EDNA3EvictionPolicy>(),
			FDNA3PerPlatformFixedChoice{GET_MEMBER_NAME_CHECKED(UDNA3Asset, ResidencyPolicy), static_cast<int32>(UE::DNA3Module::EvictionFixingResidencyPolicy), static_cast<int32>(UE::DNA3Module::FixedEvictionPolicy)}},
		{FPerPlatformDNA3ReadAheadPolicy::StaticStruct(), StaticEnum<EDNA3ReadAheadPolicy>()},
		{FPerPlatformRL5FloatingPointType::StaticStruct(), StaticEnum<ERL5CookedFloatingPointType>()},
		{FPerPlatformRL5FloatingPointModel::StaticStruct(), StaticEnum<ERL5FloatingPointModel>()},
		{FPerPlatformRL5InstructionSet::StaticStruct(), StaticEnum<ERL5InstructionSet>()},
		{FPerPlatformRL5JointsLayout::StaticStruct(), StaticEnum<ERL5CookedJointsLayout>()},
	};
}

TSharedRef<IPropertyTypeCustomization> UE::DNA3Editor::MakePerPlatformEnumCustomization(const FDNA3PerPlatformEnum& Setting)
{
	return MakeShared<Private::FDNA3PerPlatformEnumCustomization>(Setting);
}

TOptional<int32> UE::DNA3Editor::FixedChoiceOf(const TOptional<FDNA3PerPlatformFixedChoice>& FixedChoice, const TSharedRef<IPropertyHandle>& StructHandle, FName PlatformGroupName)
{
	const FStructProperty* Sibling = FixedChoice.IsSet() ? Private::SiblingOf(*StructHandle, FixedChoice->Property) : nullptr;
	TArray<UObject*> Objects;
	StructHandle->GetOuterObjects(Objects);
	if (Sibling == nullptr || Objects.IsEmpty())
	{
		return {};
	}
	for (const UObject* Object : Objects)
	{
		if (Object == nullptr || !Object->IsA(Sibling->GetOwner<UClass>())
			|| Sibling->ContainerPtrToValuePtr<FPerPlatformInt>(Object)->GetValueForPlatform(PlatformGroupName) != FixedChoice->PropertyValue)
		{
			return {};
		}
	}
	return FixedChoice->Value;
}

TSharedPtr<IPropertyHandle> UE::DNA3Editor::FindPerPlatformValue(const TSharedRef<IPropertyHandle>& StructHandle, FName PlatformGroupName)
{
	if (PlatformGroupName == NAME_None)
	{
		return StructHandle->GetChildHandle(GET_MEMBER_NAME_CHECKED(FPerPlatformInt, Default));
	}
	const TSharedPtr<IPropertyHandle> MapHandle = StructHandle->GetChildHandle(GET_MEMBER_NAME_CHECKED(FPerPlatformInt, PerPlatform));
	const int32 Entry = MapHandle.IsValid() ? Private::FindPlatformEntry(*MapHandle, PlatformGroupName) : INDEX_NONE;
	return Entry != INDEX_NONE ? MapHandle->GetChildHandle(static_cast<uint32>(Entry)) : nullptr;
}

bool UE::DNA3Editor::AddPlatformOverride(const TSharedRef<IPropertyHandle>& StructHandle, FName PlatformGroupName)
{
	const FScopedTransaction Transaction(LOCTEXT("AddPlatformOverride", "Add Platform Override"));
	const TSharedPtr<IPropertyHandle> MapHandle = StructHandle->GetChildHandle(GET_MEMBER_NAME_CHECKED(FPerPlatformInt, PerPlatform));
	const TSharedPtr<IPropertyHandle> DefaultHandle = StructHandle->GetChildHandle(GET_MEMBER_NAME_CHECKED(FPerPlatformInt, Default));
	const TSharedPtr<IPropertyHandleMap> Map = MapHandle.IsValid() ? MapHandle->AsMap() : nullptr;
	if (!Map.IsValid() || !DefaultHandle.IsValid() || Map->AddItem() != FPropertyAccess::Success)
	{
		return false;
	}
	// The added entry is the one whose key is still NAME_None.
	const int32 Added = Private::FindPlatformEntry(*MapHandle, NAME_None);
	const TSharedPtr<IPropertyHandle> Entry = Added != INDEX_NONE ? MapHandle->GetChildHandle(static_cast<uint32>(Added)) : nullptr;
	int32 Default = 0;
	return Entry.IsValid() && Entry->GetKeyHandle().IsValid() && Entry->GetKeyHandle()->SetValue(PlatformGroupName) == FPropertyAccess::Success
		&& DefaultHandle->GetValue(Default) == FPropertyAccess::Success && Entry->SetValue(Default) == FPropertyAccess::Success;
}

bool UE::DNA3Editor::RemovePlatformOverride(const TSharedRef<IPropertyHandle>& StructHandle, FName PlatformGroupName)
{
	const FScopedTransaction Transaction(LOCTEXT("RemovePlatformOverride", "Remove Platform Override"));
	const TSharedPtr<IPropertyHandle> MapHandle = StructHandle->GetChildHandle(GET_MEMBER_NAME_CHECKED(FPerPlatformInt, PerPlatform));
	const TSharedPtr<IPropertyHandleMap> Map = MapHandle.IsValid() ? MapHandle->AsMap() : nullptr;
	const int32 Entry = Map.IsValid() ? Private::FindPlatformEntry(*MapHandle, PlatformGroupName) : INDEX_NONE;
	return Entry != INDEX_NONE && Map->DeleteItem(Entry) == FPropertyAccess::Success;
}

#undef LOCTEXT_NAMESPACE
