// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "QueryEngine/QueryHandle.h"

#include "QueryEngine/QueryContext.h"
#include "QueryEngine/QueryHandleIdentity.h"
#include "QueryEngine/QuerySession.h"

#include "Misc/AssertionMacros.h"
#include "Templates/UnrealTemplate.h"

IQuerySession* GCurrentQuerySession = nullptr;

// Of the first byte of an identity: set if it is that of metadata
static constexpr uint8 GMetadataIdentityBit = 1;

FQueryHash MakeHandleIdentity(const FQueryHash& QueryIdentity, uint32 Index)
{
	FQueryHashBuilder Builder;
	Builder.Update(QueryIdentity);
	Builder.Update(&Index, sizeof(Index));
	return GetHandleIdentity(Builder.Finalize());
}

FQueryHash MakeKeyedHandleIdentity(const FQueryHash& QueryIdentity, const FQueryHash& Key)
{
	// With the tag it is longer than what MakeHandleIdentity hashes.
	static const ANSICHAR Tag[] = "Keyed";

	FQueryHashBuilder Builder;
	Builder.Update(QueryIdentity);
	Builder.Update(Tag, sizeof(Tag));
	Builder.Update(Key);
	return GetHandleIdentity(Builder.Finalize());
}

void FHandleKeyHasher::Add(FUtf8StringView Text)
{
	AddText(Text.GetData(), static_cast<uint64>(Text.Len()));
}

void FHandleKeyHasher::Add(const uLang::CUTF8StringView& Text)
{
	AddText(Text.Data(), static_cast<uint64>(Text.ByteLen()));
}

void FHandleKeyHasher::Add(const uLang::CUTF8String& Text)
{
	Add(Text.ToStringView());
}

void FHandleKeyHasher::Add(const FOffsetString& Text)
{
	Add(Text.ToView());
}

void FHandleKeyHasher::Add(const char* NullTerminatedText)
{
	Add(uLang::CUTF8StringView(NullTerminatedText));
}

FQueryHash FHandleKeyHasher::Finalize()
{
	return Builder.Finalize();
}

// The length goes before the bytes, so two lists of parts never hash the same bytes
void FHandleKeyHasher::AddText(const void* Chars, uint64 Len)
{
	const uint8 bText = 1;
	Builder.Update(&bText, sizeof(bText));
	Builder.Update(&Len, sizeof(Len));
	Builder.Update(Chars, Len);
}

void FHandleKeyHasher::AddValue(const void* Data, uint64 Size)
{
	const uint8 bText = 0;
	Builder.Update(&bText, sizeof(bText));
	Builder.Update(&Size, sizeof(Size));
	Builder.Update(Data, Size);
}

FQueryHash MakeMetadataIdentity(const FQueryHash& HandleIdentity)
{
	check(!IsMetadataIdentity(HandleIdentity));

	FQueryHash Identity = HandleIdentity;
	Identity.GetBytes()[0] |= GMetadataIdentityBit;
	return Identity;
}

bool IsMetadataIdentity(const FQueryHash& Identity)
{
	return (Identity.GetBytes()[0] & GMetadataIdentityBit) != 0;
}

FQueryHash GetHandleIdentity(const FQueryHash& Identity)
{
	FQueryHash HandleIdentity = Identity;
	HandleIdentity.GetBytes()[0] &= static_cast<uint8>(~GMetadataIdentityBit);
	return HandleIdentity;
}

// Suspends the calling query until the handle is finalized, through any forwards. Returns the read of the finalized handle.
static FDataItemRead WaitUntilFinalized(const TQueryHandleUntyped& Handle, bool bReadsContent, const FDataItemType* ReaderType = nullptr)
{
	check(!Handle.Identity.IsZero());
	check(GCurrentQuerySession != nullptr);

	// A read the query made before gives the same again: a finalized handle does not change while the session runs.
	FDataItemRead Read;
	if (GCurrentQueryContext != nullptr)
	{
		if (GCurrentQueryContext->FindOpenedHandle(Handle.Identity, ReaderType, bReadsContent, Read))
		{
			return Read;
		}
	}

	// The session follows the forwards, and resumes the query once the handle at the end is finalized.
	Read = GCurrentQuerySession->ReadDataItem(Handle.Identity, ReaderType);
	for (; Read.State != EDataItemState::Finalized; Read = GCurrentQuerySession->ReadDataItem(Handle.Identity, ReaderType))
	{
		// The context is only null for the external host, which cannot suspend, so
		// we ask the session to resolve the handle before it goes on. This can happen
		// if no queries ran that actually opened the handle this session, so the handle
		// hasn't been bound yet, but the external host wants to read from it. This is
		// expected to just be a development crutch. The eventual solution would be to
		// make sure that all handles reachable from the ultimate output are bound before
		// returning.
		if (GCurrentQueryContext == nullptr)
		{
			GCurrentQuerySession->Execute(Handle);
			continue;
		}
		GCurrentQueryContext->Suspend(Handle, Read.Handle);
	}

	if (GCurrentQueryContext != nullptr)
	{
		// Every handle in the chain is a dependency: a change to any of them changes what was read.
		GCurrentQueryContext->NotifyHandleOpened(Handle.Identity, Read.Handle, ReaderType, bReadsContent, Read.ContentHash, Read.Object);
		if (Read.bForwarded)
		{
			for (FHandleIndex Link = GCurrentQuerySession->GetDataItemForward(Read.Handle); Link.IsValid(); Link = GCurrentQuerySession->GetDataItemForward(Link))
			{
				GCurrentQueryContext->NotifyHandleOpened(GCurrentQuerySession->GetDataItemIdentity(Link), Link, ReaderType, bReadsContent, Read.ContentHash, Read.Object);
			}
		}
	}
	return Read;
}

FQueryHash TQueryHandleUntyped::GetMetadataIdentity() const
{
	return Identity.IsZero() ? FQueryHash() : MakeMetadataIdentity(Identity);
}

void TQueryHandleUntyped::Demand() const
{
	if (!Identity.IsZero())
	{
		check(GCurrentQuerySession != nullptr);
		GCurrentQuerySession->DemandDataItem(Identity);
	}
}

const void* TQueryHandleUntyped::GetUntyped(const FDataItemType* ReaderType) const
{
	if (Identity.IsZero())
	{
		return nullptr;
	}

	// Most reads are of a handle the query read before
	if (IQueryContext* Context = GCurrentQueryContext)
	{
		if (void* Object = Context->FindOpenedObject(Identity, ReaderType))
		{
			return Object;
		}
	}

	return WaitUntilFinalized(*this, true, ReaderType).Object;
}

bool TQueryHandleUntyped::IsEmpty() const
{
	return WaitUntilFinalized(*this, false).ContentHash.IsZero();
}

bool TQueryHandleUntyped::IsNullOrEmpty() const
{
	return Identity.IsZero() || IsEmpty();
}

FMemoryView TQueryHandleUntyped::GetBytes() const
{
	WaitUntilFinalized(*this, true);
	return GCurrentQuerySession->GetDataItemBytes(Identity);
}

FQueryHash TQueryHandleUntyped::GetContentHash() const
{
	return WaitUntilFinalized(*this, true).ContentHash;
}

void FOutputHandleUntyped::FinalizeBytes(TArray64<uint8>&& Bytes) const
{
	check(!Identity.IsZero());
	check(GCurrentQueryContext != nullptr);
	FinalizeMetadataEmpty();
	GCurrentQueryContext->FinalizeHandleBytes(Identity, MoveTemp(Bytes));
}

void FOutputHandleUntyped::FinalizeEmpty() const
{
	FinalizeMetadataEmpty();
	FinalizeEmptyUntyped();
}

void FOutputHandleUntyped::FinalizeEmptyUntyped() const
{
	check(!Identity.IsZero());
	check(GCurrentQueryContext != nullptr);
	GCurrentQueryContext->FinalizeHandleEmpty(Identity);
}

void FOutputHandleUntyped::FinalizeForward(const TQueryHandleUntyped& Target) const
{
	FinalizeMetadataEmpty();
	FinalizeForwardUntyped(Target);
}

void FOutputHandleUntyped::FinalizeForwardWithMetadata(const TQueryHandleUntyped& Target) const
{
	check(!Identity.IsZero() && !Target.Identity.IsZero());
	check(GCurrentQueryContext != nullptr);
	GCurrentQueryContext->FinalizeHandleForward(MakeMetadataIdentity(Identity), MakeMetadataIdentity(Target.Identity));
	FinalizeForwardUntyped(Target);
}

void FOutputHandleUntyped::FinalizeForwardUntyped(const TQueryHandleUntyped& Target) const
{
	check(!Identity.IsZero() && !Target.Identity.IsZero());
	check(GCurrentQueryContext != nullptr);
	GCurrentQueryContext->FinalizeHandleForward(Identity, Target.Identity);
}

void FOutputHandleUntyped::FinalizeMetadataUntyped(TArray64<uint8>&& Saved, const FDataItemType* Type) const
{
	check(!Identity.IsZero());
	check(GCurrentQueryContext != nullptr);
	GCurrentQueryContext->FinalizeHandle(MakeMetadataIdentity(Identity), MoveTemp(Saved), Type);
}

void FOutputHandleUntyped::FinalizeMetadataEmpty() const
{
	check(!Identity.IsZero());
	check(GCurrentQueryContext != nullptr);
	GCurrentQueryContext->FinalizeHandleEmpty(MakeMetadataIdentity(Identity));
}

void FOutputHandleUntyped::FinalizeUntyped(TArray64<uint8>&& Saved, const FDataItemType* Type) const
{
	check(!Identity.IsZero());
	check(GCurrentQueryContext != nullptr);
	GCurrentQueryContext->FinalizeHandle(Identity, MoveTemp(Saved), Type);
}
