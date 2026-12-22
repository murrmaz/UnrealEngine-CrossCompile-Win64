// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "NessRestoreOverridableInternal.h"
#include "NessBind.h"
#include "NessInternalPrivateMemberPtr.h"
#include "NessUObjectRuntime.h"
#include "Containers/Array.h"
#include "Serialization/ArchiveSerializedPropertyChain.h"
#include "UObject/Class.h"
#include "UObject/OverriddenPropertySet.h"
#include "UObject/PropertyOptional.h"
#include "UObject/UnrealType.h"

namespace Ness::UE
{

// Todo: This should be moved to an appropriate context that we can pass around.
thread_local FOverriddenPropertySet* TlsRestoreOverrides = nullptr;

NESS_DEFINE_PRIVATE_MEMBER_NAMESPACE_BEGIN(FOverriddenPropertyNode_Private)
NESS_DEFINE_PRIVATE_MEMBER_PTR(FOverriddenPropertyNode, Operation, EOverriddenPropertyOperation);
NESS_DEFINE_PRIVATE_MEMBER_PTR(FOverriddenPropertyNode, SubPropertyNodes, TArray<FOverriddenPropertyNode>);
NESS_DEFINE_PRIVATE_MEMBER_NAMESPACE_END()

void ResetOverriddenPropertyNode(FOverriddenPropertyNode& Node, EOverriddenPropertyOperation Op, TArray<FOverriddenPropertyNode> SubPropertyNodes)
{
	using namespace FOverriddenPropertyNode_Private;
	Node.*_Operation = Op;
	Node.*_SubPropertyNodes = MoveTemp(SubPropertyNodes);
}

// Editing a member of a struct that serializes its properties individually records an override on that member,
// never a Replace on the whole struct. Restore does the same, even when every member was saved, so that one
// member's override can still be cleared after a load. Assumes ESchemaFormat::StableNames.
static bool HasMemberOverrides(const FProperty* Property, FStructView SerializedStruct, const FRestoreContext& Ctx)
{
	const FStructProperty* StructProperty = CastField<FStructProperty>(Property);
	if (!StructProperty || StructProperty->Struct->UseNativeSerialization())
	{
		return false;
	}

	// A static array is saved as a struct of numbered elements, which aren't members of the element struct
	if (Property->ArrayDim != 1)
	{
		return false;
	}

	check(SerializedStruct.Schema.Id.Idx < static_cast<uint32>(Ctx.RuntimeIds.Num()));
	FBindId BindId = FBindId{reinterpret_cast<const FDeclId*>(Ctx.RuntimeIds.GetData())[SerializedStruct.Schema.Id.Idx]};

	// A custom binding saves the struct whole, see SaveStructOverrides
	const FStructDeclaration* Declaration = nullptr;
	if (!Ctx.FindStruct(BindId, /* out */ Declaration).IsSchema())
	{
		return false;
	}

	// A dense struct (e.g., atomic or immutable) is saved with every member, overridden or not
	return Declaration->Occupancy == EMemberPresence::AllowSparse;
}

static void RestoreStruct(const UStruct* Struct, FStructView StructView, FOverriddenPropertySet& Overrides, FArchiveSerializedPropertyChain& PropertyChain, const FRestoreContext& Ctx);

// Whether an optional holds a struct that restores its overrides per member, directly or inside nested optionals
static bool HasValueMemberOverrides(const FOptionalProperty* Optional, FRangeView Range, const FRestoreContext& Ctx)
{
	if (Range.IsEmpty())
	{
		return false;
	}

	const FProperty* Value = Optional->GetValueProperty();
	if (const FOptionalProperty* InnerOptional = CastField<FOptionalProperty>(Value))
	{
		return Range.IsNestedRange() && Range.GetItemType().AsRange().MaxSize == ESizeType::Uni &&
			HasValueMemberOverrides(InnerOptional, *Range.AsRanges().begin(), Ctx);
	}
	if (!Range.IsStructRange())
	{
		return false;
	}

	// A struct without members has no member that could restore an override
	const FStructView Struct = *Range.AsStructs().begin();
	return !FStructView::IsMemberless(Struct.Values) && HasMemberOverrides(Value, Struct, Ctx);
}

// Restores an optional as modified if its value restores overrides per member, else as replaced
static void RestoreOptional(FOptionalProperty* Optional, FRangeView Range, FArchiveSerializedPropertyChain& PropertyChain, 
							FOverriddenPropertySet& Overrides, const FRestoreContext& Ctx)
{
	if (!HasValueMemberOverrides(Optional, Range, Ctx))
	{
		Overrides.RestoreOverriddenPropertyOperation(EOverriddenPropertyOperation::Replace, &PropertyChain, Optional);
		return;
	}

	Overrides.RestoreOverriddenPropertyOperation(EOverriddenPropertyOperation::Modified, &PropertyChain, Optional);

	// Like the archive property chain, the value property is its own segment under the optional
	FProperty* Value = Optional->GetValueProperty();
	PropertyChain.PushProperty(Optional, Optional->IsEditorOnlyProperty());
	if (FOptionalProperty* InnerOptional = CastField<FOptionalProperty>(Value))
	{
		RestoreOptional(InnerOptional, *Range.AsRanges().begin(), PropertyChain, Overrides, Ctx);
	}
	else
	{
		// Like a struct member, the members of the value can't be relied on to restore its operation
		Overrides.RestoreOverriddenPropertyOperation(EOverriddenPropertyOperation::Modified, &PropertyChain, Value);

		PropertyChain.PushProperty(Value, Value->IsEditorOnlyProperty());
		RestoreStruct(CastFieldChecked<FStructProperty>(Value)->Struct, *Range.AsStructs().begin(), Overrides, PropertyChain, Ctx);
		PropertyChain.PopProperty(Value, Value->IsEditorOnlyProperty());
	}
	PropertyChain.PopProperty(Optional, Optional->IsEditorOnlyProperty());
}

static void RestoreProperty(FProperty* Property, 
							FMemberType Type, 
							FArchiveSerializedPropertyChain& PropertyChain,
							FOverriddenPropertySet& Overrides,
							FMemberReader& Reader,
							const FRestoreContext& Ctx)
{
	FStructView SubStructView;

	// Properties with the ExperimentalOverridableLogic flag have already been restored
	// during loading via a custom binding.
	// Note: some tests (OverridableSerializationTest) use ExperimentalOverridableLogic
	// on properties that are not currently fully supported (e.g., non-object arrays,
	// object properties, etc). Do not skip on those test-only cases, since their overrides
	// were not handled via any custom bindings.
	bool bSkipOverride = Type.IsStruct()
						&& Property->HasAnyPropertyFlags(CPF_ExperimentalOverridableLogic)
						&& (Property->IsA<FArrayProperty>() || Property->IsA<FMapProperty>());

	switch (Type.GetKind())
	{
		case EMemberKind::Leaf:
			Reader.GrabLeaf();
			break;

		case EMemberKind::Struct:
			SubStructView = Reader.GrabStruct();
			break;

		case EMemberKind::Range:
		{
			FRangeView Range = Reader.GrabRange();
			if (FOptionalProperty* Optional = CastField<FOptionalProperty>(Property))
			{
				RestoreOptional(Optional, Range, PropertyChain, Overrides, Ctx);
				return;
			}
			break;
		}
	}

	if (bSkipOverride)
	{
		return;
	}

	if (Type.IsStruct() && HasMemberOverrides(Property, SubStructView, Ctx))
	{
		// A struct is saved only when it is overridden. Its members can't be relied on to restore that:
		// an always overridden member records no operation.
		Overrides.RestoreOverriddenPropertyOperation(EOverriddenPropertyOperation::Modified, &PropertyChain, Property);

		PropertyChain.PushProperty(Property, Property->IsEditorOnlyProperty());
		RestoreStruct(CastFieldChecked<FStructProperty>(Property)->Struct, SubStructView, Overrides, PropertyChain, Ctx);
		PropertyChain.PopProperty(Property, Property->IsEditorOnlyProperty());
	}
	else
	{
		// Note that non-overridable array properties and non-object overridable array
		// properties are ranges. We treat every other non-overridable container as
		// a replace operation.
		Overrides.RestoreOverriddenPropertyOperation(EOverriddenPropertyOperation::Replace, &PropertyChain, Property);
	}
}

static void RestoreStruct(const UStruct* Struct, 
							FStructView StructView,
							FOverriddenPropertySet& Overrides,
							FArchiveSerializedPropertyChain& PropertyChain,
							const FRestoreContext& Ctx)
{	
	FMemberReader It(StructView);

	while (It.HasMore())
	{
		if (It.HasSuper())
		{
			FStructView Super = It.GrabStruct();
			RestoreStruct(Struct, Super, Overrides, PropertyChain, Ctx);
			continue;
		}
		if (FOptionalMemberId Name = It.PeekName())
		{
			FMemberType Type = It.PeekType();

			FName MemberFName = GIds.Indexer.ResolveName(Name.Get().Id).ToName();
			checkSlow(MemberFName != NAME_None);

			if (FProperty* Property = Struct->FindPropertyByName(MemberFName))
			{
				RestoreProperty(Property, Type, PropertyChain,
								Overrides, It, Ctx);

				continue;
			}
		}
		It.SkipMember();
	}
}

void RestoreStructOverrides(const UStruct* Struct, FStructView StructView, 
							FOverriddenPropertySet& Overrides, 
							const FRestoreContext& Ctx)
{
	FArchiveSerializedPropertyChain PropertyChain;

	RestoreStruct(Struct, StructView, Overrides, PropertyChain, Ctx);
}

FScopeRestoreOverrides::FScopeRestoreOverrides(FOverriddenPropertySet* OverriddenProperties)
	: PrevOverrides(TlsRestoreOverrides)
{
	TlsRestoreOverrides = OverriddenProperties;
}

FScopeRestoreOverrides::~FScopeRestoreOverrides()
{
	TlsRestoreOverrides = PrevOverrides;
}

FOverriddenPropertySet* GetRestoreOverrides()
{
	return TlsRestoreOverrides;
}

} // namespace Ness::UE
