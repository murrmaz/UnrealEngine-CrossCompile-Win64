// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CoreTypes.h"
#include "Online/Trace/AttributeKey.h"
#include "Online/Trace/OnlineTracingMacros.h"
#include "Online/Trace/Span.h"
#include "Online/Trace/SpanPool.h"
#include "Online/Trace/TraceNameCacheWord.h"
#include "Online/Trace/TraceNameRegistry.h"
#include "Online/Trace/TraceProvider.h"
#include "Online/Trace/TraceScope.h"
#include "Online/Trace/TracingProvider.h"
#include "SpanPoolTestUtils.h"
#include "SpanTestUtils.h"
#include "TestDeclarations.h"
#include "TestHarness.h"
#include "TraceNameCacheWordTestAccess.h"
#include "TracingInstallTestUtils.h"

// Where the registry ids of declared keys, scopes and literal names are kept, and the pool's lookups through them.

namespace UE::Online::Trace
{

namespace
{
	UE_ONLINE_TRACE_DECLARE_ATTRIBUTE(CachedKey, Int64, "cache.key", None);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(CachedKeyAsText, "cache.key", None, Identifier, 4096);
	UE_ONLINE_TRACE_DECLARE_ATTRIBUTE(OtherCachedKey, Bool, "cache.other", Pii);
	UE_ONLINE_TRACE_DECLARE_ATTRIBUTE(OtherInt64Key, Int64, "cache.int64.other", Pii);

	/** A scope no module lists, so a test can look its name up without enabling it. */
	constinit FTraceScope CachedScope("Cache.Scope");

	using FWord = FTraceNameCacheWordTestAccess;
}

// A declared key carrying a cache word is still a constant.
static_assert(CachedKey.GetName().Len() == 9 && CachedKey.GetType() == EAttributeType::Int64 && CachedKey.GetSensitivity() == EAttributeSensitivity::None);

TEST_CASE("Name cache - a declared key keeps its id in itself, tied to one registry and epoch: another registry or a new epoch looks it up again", "[OnlineTracing][NameCache]")
{
	FTraceNameRegistryHolder First;
	FTraceNameRegistryHolder Second;
	// A copy starts with an empty cache, so this test does not depend on what earlier tests cached in the key itself.
	const TAttributeKey<EAttributeType::Int64> Key = CachedKey;
	CHECK(FWord::GetPacked(Key) == 0);

	const FAttributeKeyId InFirst = FTraceNameCache::GetDeclaredKey(First.Get(), Key);
	REQUIRE(InFirst.IsValid());
	CHECK(FWord::GetEpoch(Key) == First.Get().GetEpoch());
	CHECK(FWord::GetId(Key) == InFirst.GetValue());
	CHECK(FTraceNameCache::GetDeclaredKey(First.Get(), Key) == InFirst);

	// The second registry holds another name first, so the same key gets another id there.
	REQUIRE(Second.Get().RegisterAttributeKey(OtherCachedKey).IsValid());
	const FAttributeKeyId InSecond = FTraceNameCache::GetDeclaredKey(Second.Get(), Key);
	REQUIRE(InSecond.IsValid());
	CHECK(InSecond != InFirst);
	CHECK(FWord::GetEpoch(Key) == Second.Get().GetEpoch());
	CHECK(Second.Get().Resolve(InSecond).Equals(ANSITEXTVIEW("cache.key"), ESearchCase::CaseSensitive));
	CHECK(FTraceNameCache::GetDeclaredKey(First.Get(), Key) == InFirst);

	First.Get().StartNewEpoch();
	CHECK(First.Get().GetNumEntries(ETraceNamePartition::AttributeKey) == 0);
	const FAttributeKeyId AfterEpoch = FTraceNameCache::GetDeclaredKey(First.Get(), Key);
	CHECK(AfterEpoch.IsValid());
	CHECK(First.Get().GetNumEntries(ETraceNamePartition::AttributeKey) == 1);
	CHECK(FWord::GetEpoch(Key) == First.Get().GetEpoch());
}

TEST_CASE("Name cache - a declared key assigned over another resolves to the new name, not the old cached id", "[OnlineTracing][NameCache]")
{
	FTraceNameRegistryHolder Holder;
	FTraceNameRegistry& Registry = Holder.Get();
	TAttributeKey<EAttributeType::Int64> Key = CachedKey;
	const FAttributeKeyId First = FTraceNameCache::GetDeclaredKey(Registry, Key);
	REQUIRE(First.IsValid());
	Key = OtherInt64Key;
	CHECK(FWord::GetPacked(Key) == 0);
	CHECK(Key.GetSensitivity() == EAttributeSensitivity::Pii);
	const FAttributeKeyId After = FTraceNameCache::GetDeclaredKey(Registry, Key);
	REQUIRE(After.IsValid());
	CHECK(After != First);
	CHECK(Registry.Resolve(After).Equals(OtherInt64Key.GetName(), ESearchCase::CaseSensitive));
}

TEST_CASE("Name cache - a key cached as conflicting counts each lookup through it, as its registration was counted", "[OnlineTracing][NameCache]")
{
	FTraceNameRegistryHolder Holder;
	FTraceNameRegistry& Registry = Holder.Get();
	const TAttributeKey<EAttributeType::Int64> Key = CachedKey;
	const TAttributeKey<EAttributeType::String> Conflicting = CachedKeyAsText;
	REQUIRE(FTraceNameCache::GetDeclaredKey(Registry, Key).IsValid());
	TestUtils::FScopedWarningCapture Warnings;
	CHECK_FALSE(FTraceNameCache::GetDeclaredKey(Registry, Conflicting).IsValid());
	CHECK(FWord::GetEpoch(Conflicting) == Registry.GetEpoch());
	CHECK_FALSE(FTraceNameCache::GetDeclaredKey(Registry, Conflicting).IsValid());
	CHECK_FALSE(FTraceNameCache::GetDeclaredKey(Registry, Conflicting).IsValid());
	CHECK(Registry.GetNumKeyConflicts() == 3);
	CHECK(Warnings.GetLines().Num() == 1);
}

TEST_CASE("Name cache - a scope keeps its name's id in itself, tied to one registry and epoch", "[OnlineTracing][NameCache]")
{
	FTraceNameRegistryHolder First;
	FTraceNameRegistryHolder Second;
	REQUIRE(Second.Get().RegisterScopeName("Cache.Before").IsValid());
	const FScopeNameId InFirst = FTraceNameCache::GetScopeName(First.Get(), CachedScope);
	REQUIRE(InFirst.IsValid());
	CHECK(FWord::GetEpoch(CachedScope) == First.Get().GetEpoch());
	const FScopeNameId InSecond = FTraceNameCache::GetScopeName(Second.Get(), CachedScope);
	REQUIRE(InSecond.IsValid());
	CHECK(InSecond != InFirst);
	CHECK(FWord::GetEpoch(CachedScope) == Second.Get().GetEpoch());
	CHECK(Second.Get().Resolve(InSecond).Equals(ANSITEXTVIEW("Cache.Scope"), ESearchCase::CaseSensitive));
	CHECK(First.Get().GetNumEntries(ETraceNamePartition::ScopeName) == 1);
	CHECK(Second.Get().GetNumEntries(ETraceNamePartition::ScopeName) == 2);
}

TEST_CASE("Name cache - a call-site cache used for another partition looks the name up again, never returning the first partition's id", "[OnlineTracing][NameCache]")
{
	FTraceNameRegistryHolder Holder;
	FTraceNameRegistry& Registry = Holder.Get();
	REQUIRE(Registry.RegisterEventName(ANSITEXTVIEW("cache.event.first")).GetValue() == 1);
	REQUIRE(Registry.RegisterEventName(ANSITEXTVIEW("cache.event.second")).GetValue() == 2);
	FTraceNameCache Cache;
	const FSpanNameId SpanName = Cache.GetSpanName(Registry, ANSITEXTVIEW("cache.span"));
	REQUIRE(SpanName.GetValue() == 2);
	const FEventNameId EventName = Cache.GetEventName(Registry, ANSITEXTVIEW("cache.event"));
	CHECK(EventName.GetValue() == 3);
	CHECK(Registry.Resolve(EventName).Equals(ANSITEXTVIEW("cache.event"), ESearchCase::CaseSensitive));
	CHECK(Cache.GetNumMisses() == 2);
}

TEST_CASE("Span pool - span and event names are registered once: one entry each, however many spans, with the key and scope cached", "[OnlineTracing][SpanPool][NameCache]")
{
	TestUtils::FScopedPoolProvider Provider;
	for (int32 Index = 0; Index < 3; ++Index)
	{
		FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Cache.Span", { .Parent = FSpanParent::Root() });
		UE_ONLINE_TRACE_ADD_EVENT(Span, "cache.event", CachedKey, Index);
		UE_ONLINE_TRACE_SET_ATTR(Span, CachedKey, Index);
	}
	const FTraceNameRegistry& Registry = Provider.GetRegistry();
	CHECK(Registry.GetNumEntries(ETraceNamePartition::SpanName) == 1);
	// The pool registered its own suspended event's name when it was made.
	CHECK(Registry.GetNumEntries(ETraceNamePartition::EventName) == 2);
	CHECK(Registry.GetNumEntries(ETraceNamePartition::AttributeKey) == 1);
	CHECK(Registry.GetNumEntries(ETraceNamePartition::ScopeName) == 1);
	CHECK(Registry.Find<ETraceNamePartition::SpanName>("Cache.Span").IsValid());
	CHECK(Registry.Find<ETraceNamePartition::EventName>("cache.event").IsValid());
	CHECK(FTraceNameCacheWordTestAccess::GetEpoch(CachedKey) == Registry.GetEpoch());
	CHECK(FTraceNameCacheWordTestAccess::GetEpoch(OnlineTracingTestScope) == Registry.GetEpoch());
}

TEST_CASE("Span pool - a span whose name the registry refuses records under the unregistered name, and each such span is counted", "[OnlineTracing][SpanPool][NameCache]")
{
	FTraceNameRegistryConfig Caps;
	Caps.SpanNames = { 1, 1024 };
	TestUtils::FScopedPoolProvider Provider(Caps, [](FTracingProviderConfig&) {});
	TestUtils::FScopedWarningCapture Warnings;
	FOwnedSpan Kept = StartSpan(OnlineTracingTestScope, "Cache.Kept", { .Parent = FSpanParent::Root() });
	FOwnedSpan First = StartSpan(OnlineTracingTestScope, "Cache.Refused", { .Parent = FSpanParent::Root() });
	FOwnedSpan Second = StartSpan(OnlineTracingTestScope, "Cache.Refused", { .Parent = FSpanParent::Root() });
	REQUIRE(First.IsRecording());
	const FSpanSnapshot Refused = Provider.RequireSlot(First.GetContext());
	CHECK(Refused.Name == FTraceNameRegistry::UnregisteredSpanNameId);
	CHECK(Provider.GetRegistry().GetNumUnregisteredSpans() == 2);
	CHECK(Warnings.GetLines().Num() == 1);
	const FSpanSnapshot KeptSlot = Provider.RequireSlot(Kept.GetContext());
	CHECK(Provider.GetRegistry().Resolve(KeptSlot.Name).Equals(ANSITEXTVIEW("Cache.Kept"), ESearchCase::CaseSensitive));
}

TEST_CASE("Span pool - pools with registries of their own each record the scope and key ids their own registry gives", "[OnlineTracing][SpanPool][NameCache]")
{
	for (int32 Round = 0; Round < 2; ++Round)
	{
		CAPTURE(Round);
		TestUtils::FScopedPoolProvider Provider;
		FTraceNameRegistry& Registry = Provider.GetRegistry();
		// Another name first in the second round, so the ids differ from the first round's.
		if (Round == 1)
		{
			REQUIRE(Registry.RegisterScopeName("Cache.First").IsValid());
			REQUIRE(Registry.RegisterAttributeKey(OtherCachedKey).IsValid());
		}
		FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Cache.Round", { .Parent = FSpanParent::Root() });
		UE_ONLINE_TRACE_SET_ATTR(Span, CachedKey, Round);
		const FSpanContext Context = Span.GetContext();
		Span.End();
		const FSpanSnapshot Slot = Provider.RequireSlot(Context);
		CHECK(Registry.Resolve(Slot.Scope).Equals(ANSITEXTVIEW("OnlineTracing.Test"), ESearchCase::CaseSensitive));
		REQUIRE(Slot.Attributes.Num() == 1);
		CHECK(Registry.Resolve(Slot.Attributes[0].Key).Equals(ANSITEXTVIEW("cache.key"), ESearchCase::CaseSensitive));
		CHECK(FWord::GetEpoch(OnlineTracingTestScope) == Registry.GetEpoch());
		// The pool looked both up through the words they carry, so each now holds this registry's epoch.
		CHECK(FWord::GetEpoch(CachedKey) == Registry.GetEpoch());
	}
}

TEST_CASE("Install - the pool interns into the registry the install host configured, and leaves the process-wide one alone", "[OnlineTracing][Install][NameCache]")
{
	TestUtils::FScopedTracingInstall Install;
	Install.StartupWithTestScope();
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Install.HostRegistry.Only", { .Parent = FSpanParent::Root() });
	REQUIRE(Span.IsRecording());
	UE_ONLINE_TRACE_ADD_EVENT(Span, "install.host_registry.only");
	Span.End();
	FTraceNameRegistry& HostRegistry = Install.Host.Registry.Get();
	CHECK(HostRegistry.Find<ETraceNamePartition::SpanName>("Install.HostRegistry.Only").IsValid());
	CHECK(HostRegistry.Find<ETraceNamePartition::EventName>("install.host_registry.only").IsValid());
	CHECK(HostRegistry.Find<ETraceNamePartition::ScopeName>("OnlineTracing.Test").IsValid());
	CHECK(&FTracingProviderTestAccess::GetPool(Install.GetInstalledProvider()).GetRegistry() == &HostRegistry);
	CHECK_FALSE(FTraceNameRegistry::Get().Find<ETraceNamePartition::SpanName>("Install.HostRegistry.Only").IsValid());
	CHECK_FALSE(FTraceNameRegistry::Get().Find<ETraceNamePartition::EventName>("install.host_registry.only").IsValid());
}

} // UE::Online::Trace
