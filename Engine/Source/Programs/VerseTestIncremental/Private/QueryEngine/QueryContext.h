// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "QueryEngine/OffsetPtr.h"
#include "QueryEngine/PackedData.h"
#include "QueryEngine/QueryHandle.h"
#include "QueryEngine/QueryHash.h"
#include "QueryEngine/QuerySession.h"

#include "Containers/Array.h"
#include "Containers/StringView.h"
#include "HAL/Platform.h"
#include "NessCtti.h"
#include "Templates/UnrealTemplate.h"

#include "uLang/Common/Text/UTF8String.h"

#include <type_traits>

class IQueryContext;
class IQueryFileSystem;
class IQuerySession;
struct FDirectoryListing;

extern IQueryContext* GCurrentQueryContext;

/** Hashes the parts of the key of a handle, in order. */
class FHandleKeyHasher
{
public:
	void Add(FUtf8StringView Text);
	void Add(const uLang::CUTF8StringView& Text);
	void Add(const uLang::CUTF8String& Text);
	void Add(const FOffsetString& Text);
	void Add(const char* NullTerminatedText);

	// A number, an enum, a handle, or a reflected struct of those and of strings. A struct is hashed member by member:
	// what its padding holds is not part of the key.
	template <typename TPart>
		requires (!std::is_pointer_v<TPart>)
	void Add(const TPart& Part)
	{
		if constexpr (TIsOffsetArray<TPart>)
		{
			const int32 Num = Part.Num();
			AddValue(&Num, sizeof(Num));
			for (const auto& Item : Part)
			{
				Add(Item);
			}
		}
		else if constexpr (TIsOffsetPtr<TPart>)
		{
			const bool bSet = static_cast<bool>(Part);
			AddValue(&bSet, sizeof(bSet));
			if (bSet)
			{
				Add(*Part);
			}
		}
		else if constexpr (std::is_array_v<TPart>)
		{
			for (const auto& Item : Part)
			{
				Add(Item);
			}
		}
		else if constexpr (Ness::CttiReflected<TPart> && std::is_class_v<TPart>)
		{
			Ness::ForEachVar<Ness::CttiOf<TPart>>([this, &Part]<class Var>()
			{
				Add(*reinterpret_cast<const typename Var::Type*>(reinterpret_cast<const uint8*>(&Part) + Var::Offset));
			});
		}
		else
		{
			static_assert(std::is_arithmetic_v<TPart> || std::is_enum_v<TPart> || TIsPackedLeaf<TPart>, "A part of a handle key is a string, a number, an enum, a handle, or a reflected struct of those");
			static_assert(std::has_unique_object_representations_v<TPart> || std::is_floating_point_v<TPart>);
			AddValue(&Part, sizeof(TPart));
		}
	}

	FQueryHash Finalize();

private:
	void AddText(const void* Chars, uint64 Len);
	void AddValue(const void* Data, uint64 Size);

	FQueryHashBuilder Builder;
};

class IQueryContext
{
public:
	virtual ~IQueryContext() = default;

	/**
	 * Asks for the output of a sub-query. The sub-query does not run until the output is demanded, which reading it does.
	 * See IQuerySession::RequestQuery.
	 */
	template <typename... TParams, typename... TArgs>
	auto Execute(void (*Function)(IQueryContext&, TParams...), TArgs&&... Args)
	{
		return GetSession().RequestQuery(Function, Forward<TArgs>(Args)...);
	}

	/**
	 * As Execute, and demands the output, see TQueryHandleUntyped::Demand: for an output the calling query goes on to read.
	 * The sub-query is queued, and runs after the calling query returns or suspends.
	 */
	template <typename... TParams, typename... TArgs>
	auto ExecuteAndDemand(void (*Function)(IQueryContext&, TParams...), TArgs&&... Args)
	{
		auto Output = GetSession().RequestQuery(Function, Forward<TArgs>(Args)...);
		Output.Demand();
		return Output;
	}

	template <typename T>
	TOutputHandle<T> CreateHandle()
	{
		TOutputHandle<T> Handle;
		Handle.Identity = CreateHandleIdentity();
		return Handle;
	}

	// A handle whose identity is the query's and the parts of a key in order, and not the order of creation. A part is
	// a string, a number, an enum, a handle, or a reflected struct of those. A query makes one handle per key: one that
	// makes handles for more than one kind of thing gives the kind as a part. One that a later run does not make is orphaned.
	template <typename T, typename TFirstPart, typename... TParts>
	TOutputHandle<T> CreateHandle(const TFirstPart& FirstPart, const TParts&... Parts)
	{
		FHandleKeyHasher Hasher;
		Hasher.Add(FirstPart);
		(Hasher.Add(Parts), ...);

		TOutputHandle<T> Handle;
		Handle.Identity = CreateKeyedHandleIdentity(Hasher.Finalize());
		return Handle;
	}

	// Bytes of the file at its current hash, empty if it cannot be opened. Does not suspend.
	TQueryHandleUntyped ReadFile(const uLang::CUTF8String& Path);

	// Entries of the directory at its current hash, empty if it cannot be enumerated. Does not suspend.
	TQueryHandle<FDirectoryListing> ListDirectory(const uLang::CUTF8String& Path, bool bRecurse);

	// The struct of the type that the query's registration was given with AddData, loaded from its saved bytes.
	// The registration keeps it: every run of the query reads the same one.
	template <typename T>
	const T* GetQueryData()
	{
		return static_cast<const T*>(GetQueryData(&TDataItemType<T>));
	}

	virtual IQueryFileSystem& GetFileSystem() = 0;

	virtual IQuerySession& GetSession() = 0;

	/**
	 * The query read the handle, which is finalized. ReaderType is the type it read the value as, null if it did not read a typed value.
	 * bReadsContent is false if it only asked whether the handle is empty: it then depends on that alone.
	 * ContentHash is the handle's, zero if it is empty. Object is the value as ReaderType, null if there is none.
	 * Handle is where the session has the handle, see FDataItemRead.
	 */
	virtual void NotifyHandleOpened(const FQueryHash& Identity, FHandleIndex Handle, const FDataItemType* ReaderType, bool bReadsContent, const FQueryHash& ContentHash, void* Object) = 0;

	/**
	 * What the handle gave when the query made this same read of it before: of its content or of its emptiness, as this type.
	 * False if it did not, and the read then goes to the session.
	 */
	virtual bool FindOpenedHandle(const FQueryHash& Identity, const FDataItemType* ReaderType, bool bReadsContent, FDataItemRead& OutRead) = 0;

	/** The value the query read of the handle's content as this type before. Null if it did not, or the handle is empty. */
	virtual void* FindOpenedObject(const FQueryHash& Identity, const FDataItemType* ReaderType) = 0;

	/** See IQuerySession::FinalizeDataItem. */
	virtual void FinalizeHandle(const FQueryHash& Identity, TArray64<uint8>&& Saved, const FDataItemType* Type) = 0;
	virtual void FinalizeHandleBytes(const FQueryHash& Identity, TArray64<uint8>&& Bytes) = 0;
	virtual void FinalizeHandleEmpty(const FQueryHash& Identity) = 0;
	virtual void FinalizeHandleForward(const FQueryHash& Identity, const FQueryHash& Target) = 0;

	// HandleIndex is where the session has the handle, see FDataItemRead
	virtual void Suspend(const TQueryHandleUntyped& Handle, FHandleIndex HandleIndex) = 0;

protected:
	virtual const void* GetQueryData(const FDataItemType* Type) = 0;

	/** Makes the slot of the query's next handle. */
	virtual FQueryHash CreateHandleIdentity() = 0;

	/** Makes the slot of the query's handle for Key. */
	virtual FQueryHash CreateKeyedHandleIdentity(const FQueryHash& Key) = 0;
};
