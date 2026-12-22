// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "NessTypes.h"
#include "Containers/Set.h"
#include "Containers/StringView.h"
#include "HAL/UnrealMemory.h"
#include "NessIdSet.h"
#include "Templates/TypeHash.h"

#define UE_API NESSCORE_API

namespace Ness
{

class FNestedScopeIndexer
{
public:
	UE_API FNestedScopeId				Index(FNestedScope Scope);
	FNestedScopeId						Index(FScopeId Outer, FFlatScopeId Inner)			{ return Index({Outer, Inner}); }
	UE_API FNestedScope					Resolve(FNestedScopeId Id) const;
	uint32								Num() const											{ return Scopes.Num(); }

private:
	TIdSet<FNestedScope>				Scopes;
};

//////////////////////////////////////////////////////////////////////////

struct FParametricEntry
{
	uint32								Hash;
	FOptionalConcreteTypenameId			Name;
	uint32								Num;
	const FType*						Ptr;

	bool								operator == (const FParametricEntry& Rhs) const;
	friend uint32						GetTypeHash(const FParametricEntry& Rhs);
};

class FParametricTypeIndexer
{
public:
	UE_API								FParametricTypeIndexer();
	UE_API								~FParametricTypeIndexer();
	UE_API FParametricTypeId			Index(FParametricTypeView View);
	UE_API FParametricTypeView			Resolve(FParametricTypeId Id) const;
	uint32								Num() const					{ return Types.Num(); }

private:
	TIdSet<FParametricEntry>			Types;
};

//////////////////////////////////////////////////////////////////////////

// Allows indexing composite ids from existing primitive runtime ids, 
// e.g. struct ids, nested scopes or parametric types
class FIdIndexerBase : public FRuntimeIds
{
public:
	UE_API								FIdIndexerBase();
	UE_API								~FIdIndexerBase();
	UE_API FScopeId						NestFlatScope(FScopeId Outer, FFlatScopeId Inner);
	UE_API FScopeId						NestReversedScopes(TConstArrayView<FFlatScopeId> Inners);
	UE_API FParametricTypeId			MakeParametricTypeId(FOptionalConcreteTypenameId Name, TConstArrayView<FType> Params);
	UE_API FType						MakeParametricType(FType Type, TConstArrayView<FType> Params);
	UE_API FType						MakeAnonymousParametricType(TConstArrayView<FType> Params);
	FType								MakeLeafParameter(FUnpackedLeafType Leaf)			{ return { NoId, FTypenameId(Leaves[uint8(Leaf.Type)][uint8(Leaf.Width)]) }; }
	FType								MakeRangeParameter(ESizeType SizeType)				{ return { NoId, FTypenameId(Ranges[uint8(SizeType)]) }; }

	UE_API FEnumId						IndexEnum(FType Type);
	UE_API FStructId					IndexStruct(FType Type);
	FDeclId								IndexDeclId(FType Type)								{ return FDeclId{IndexStruct(Type)}; }
	FBindId								IndexBindId(FType Type)								{ return FBindId{IndexStruct(Type)}; }
	
	virtual uint32						NumNestedScopes() const override final				{ return NestedScopes.Num(); }
	virtual uint32						NumParametricTypes() const override final			{ return ParametricTypes.Num(); }
	virtual uint32						NumEnums() const override final						{ return Enums.Num(); }
	virtual uint32						NumStructs() const override final					{ return Structs.Num(); }
	
	virtual FNestedScope				Resolve(FNestedScopeId Id) const override final		{ return NestedScopes.Resolve(Id); }
	virtual FParametricTypeView			Resolve(FParametricTypeId Id) const override final	{ return ParametricTypes.Resolve(Id); }
	UE_API virtual FType				Resolve(FEnumId Id) const override final;
	UE_API virtual FType				Resolve(FStructId Id) const override final;
	
	const FNestedScopeIndexer&			GetNestedScopes() const								{ return NestedScopes; }
	const FParametricTypeIndexer&		GetParametricTypes() const							{ return ParametricTypes; }
protected:
	FNestedScopeIndexer					NestedScopes;
	FParametricTypeIndexer				ParametricTypes;
	TIdSet<FType>						Enums;
	TIdSet<FType>						Structs;
	FConcreteTypenameId					Leaves[8][4];
	FConcreteTypenameId					Ranges[9];
	
	UE_API FNameId						IndexDecimal(uint64 Parameter);
	UE_API void							InitParameterNames();
	FConcreteTypenameId					InitParameterName(FAnsiStringView Name)				{ return {IndexLiteral(Name)}; }

private:
	friend class FLiteralIndexerBase;
	virtual FNameId						IndexLiteral(FAnsiStringView Name) = 0;
};

using FNumeralSequence = TConstArrayView<FMemberId>;

// Allows indexing new primitive runtime ids from string literals, on top of indexing composite ids
class FLiteralIndexerBase : public FIdIndexerBase
{
public:
	// Override to split scope into parts, default implementation assumes a single flat scope
	virtual FScopeId					IndexScopeLiteral(FAnsiStringView Scope)			{ return Scope.Len() ? FScopeId(FFlatScopeId{IndexLiteral(Scope)}) : NoId; }
	FConcreteTypenameId					IndexTypenameLiteral(FAnsiStringView Type)			{ return {IndexLiteral(Type)}; }
	FConcreteTypenameId					IndexTypenameDecimal(uint64 Constant)				{ return {FIdIndexerBase::IndexDecimal(Constant)}; }
	FNameId								IndexEnumeratorLiteral(FAnsiStringView Flag)		{ return IndexLiteral(Flag); }
	FMemberId							IndexMemberLiteral(FAnsiStringView Member)			{ return {IndexLiteral(Member)}; }
	UE_API FMemberId					IndexMemberNumeral(uint16 Numeral);
	
	// Index numerals 0 to N-1
	// @pre N <= MaxNumerals
	// @return valid for the lifetime of the indexer
	UE_API FNumeralSequence				IndexMemberNumerals(uint32 N);

protected:
	UE_API								FLiteralIndexerBase();
	UE_API								~FLiteralIndexerBase();

private:
	// Temporary implementation for numeral structs with members named 0, 1, 2, ..
	// FMemberId or FNameId might become either a name string or int32/uint16 number
	struct FNumerals;
	static constexpr uint32				MaxNumerals = 65536;
	FNumerals*							GrowNumerals(uint32 N);
	std::atomic<FNumerals*>				Numerals = nullptr;
	::UE::FSharedMutex					NumeralsLock;
};

template<class NameType>
void AppendString(FUtf8StringBuilderBase& Out, const NameType& Str);

// Indexes runtime FNameId from unique NameT instances or NameT-constructible types
template<class NameT>
class TIdIndexer : public FLiteralIndexerBase
{
public:
	using FIdIndexerBase::AppendString;

	TIdIndexer() { InitParameterNames(); }

	FNameId										MakeName(FNameId Name)					{ return Name; }
	template<int N>	FNameId						MakeName(const char (&Name)[N])			{ return MakeName(FAnsiStringView(Name, N - 1)); }
	template<typename T> FNameId				MakeName(T&& Name)						{ return { Names.FindOrAdd(NameT(Forward<T>(Name))) }; }
	template<typename T> FMemberId				NameMember(T&& Name)					{ return { MakeName(Forward<T>(Name)) }; }
	template<typename T> FConcreteTypenameId	NameType(T&& Name)						{ return { MakeName(Forward<T>(Name)) }; }
	template<typename T> FFlatScopeId			NameScope(T&& Name)						{ return { MakeName(Forward<T>(Name)) }; }
	template<typename T> FScopeId				MakeScope(T&& Name)						{ return FScopeId(NameScope(Forward<T>(Name))); }
	template<typename T> FScopeId				NestScope(FScopeId Outer, T&& Inner)	{ return NestFlatScope(Outer, NameScope(Forward<T>(Inner))); }
	template<typename T> FTypenameId			MakeTypename(T&& Name)					{ return FTypenameId(NameType(Forward<T>(Name))); }
	template<typename T> FType					MakeType(T&& Scope, T&& Name)			{ return { MakeScope(Forward<T>(Scope)), MakeTypename(Forward<T>(Name)) }; }

	NameT										ResolveName(FNameId Id)	const			{ return Names.Resolve(Id.Idx); }
	virtual uint32								NumNames() const override final			{ return Names.Num(); }

	FConcreteTypenameId							IndexRangeBindName(FAnsiStringView Str) { return InitParameterName(Str); }

protected:
	TIdSet<NameT>								Names;

	virtual void	AppendString(FUtf8Builder& Out, FNameId Id) const override final	{ Ness::AppendString(Out, ResolveName(Id));}
	virtual FNameId	IndexLiteral(FAnsiStringView Name) override final					{ return MakeName(NameT(Name)); }
};

} // namespace Ness

#undef UE_API
