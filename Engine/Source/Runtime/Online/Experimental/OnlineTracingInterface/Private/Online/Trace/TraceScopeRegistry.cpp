// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Async/Mutex.h"
#include "Async/UniqueLock.h"
#include "Containers/UnrealString.h"
#include "Misc/AssertionMacros.h"
#include "Online/Trace/TraceProvider.h"
#include "Online/Trace/TraceScope.h"
#include "Templates/UnrealTemplate.h"

#include <atomic>

namespace UE::Online::Trace::Private
{

/** The process-wide list of scopes and the installed provider, changed together under one lock. */
class FTraceScopeRegistry
{
public:
	/** Lists Scope. False, after a failed ensure, when it is already listed or the call comes from a registry callback. */
	static bool Register(FTraceScope& Scope)
	{
		if (!EnsureNotInCallback())
		{
			return false;
		}
		bool bAlreadyListed = false;
		bool bNameTaken = false;
		{
			UE::TUniqueLock Lock(Mutex);
			for (const FTraceScope* Listed = FirstScope; Listed && !bAlreadyListed; Listed = Listed->NextRegistered)
			{
				bAlreadyListed = Listed == &Scope;
				// Configuration sections ignore case, so names that differ only in case would share one setting.
				bNameTaken = bNameTaken || Listed->GetName().Equals(Scope.GetName(), ESearchCase::IgnoreCase);
			}
			if (!bAlreadyListed)
			{
				Scope.NextRegistered = FirstScope;
				FirstScope = &Scope;
				ApplyProvider(Scope, Provider.load(std::memory_order_relaxed));
			}
		}

		// Reported once the lock is released, so a slow report, or a report handler that lists scopes, cannot stall
		// or deadlock the registry.
		if (bAlreadyListed)
		{
			ensureMsgf(false, TEXT("Trace scope %s is registered twice; the second registration is refused."), *FString(Scope.GetName()));
			return false;
		}
		// Reported, not refused: a scope named like another, in any case, stays a second scope with its own quota.
		ensureMsgf(!bNameTaken, TEXT("Another listed trace scope is already named %s; providers and configuration cannot tell the two apart."), *FString(Scope.GetName()));
		return true;
	}

	static void Unregister(FTraceScope& Scope)
	{
		if (bInCallback)
		{
			// Refusing would leave the scope of an unloading module in the list, to be read after it is freed.
			LowLevelFatalError(TEXT("Trace scope %s was unregistered from a trace provider callback or scope visitor, while the trace scope registry is locked."), *FString(Scope.GetName()));
		}
		UE::TUniqueLock Lock(Mutex);
		for (FTraceScope** Link = &FirstScope; *Link; Link = &(*Link)->NextRegistered)
		{
			if (*Link == &Scope)
			{
				*Link = Scope.NextRegistered;
				break;
			}
		}
		Scope.NextRegistered = nullptr;
		Scope.bEnabled.store(false, std::memory_order_relaxed);
	}

	static ITraceProvider* GetProvider()
	{
		return Provider.load(std::memory_order_acquire);
	}

	static ITraceProvider* SetProvider(ITraceProvider* const NewProvider)
	{
		if (!EnsureNotInCallback())
		{
			return Provider.load(std::memory_order_acquire);
		}
		UE::TUniqueLock Lock(Mutex);
		ITraceProvider* const PreviousProvider = Provider.exchange(NewProvider, std::memory_order_acq_rel);
		ApplyProviderToAll(NewProvider);
		return PreviousProvider;
	}

	static bool TrySetProvider(ITraceProvider* const NewProvider)
	{
		if (!EnsureNotInCallback())
		{
			return false;
		}
		UE::TUniqueLock Lock(Mutex);
		// The lock orders every store, so a compare-exchange would add nothing.
		if (Provider.load(std::memory_order_relaxed) != nullptr)
		{
			return false;
		}
		Provider.store(NewProvider, std::memory_order_release);
		ApplyProviderToAll(NewProvider);
		return true;
	}

	static void Refresh()
	{
		if (!EnsureNotInCallback())
		{
			return;
		}
		UE::TUniqueLock Lock(Mutex);
		ApplyProviderToAll(Provider.load(std::memory_order_relaxed));
	}

	static void ForEach(const TFunctionRef<void(const FTraceScope&)> Visitor)
	{
		if (!EnsureNotInCallback())
		{
			return;
		}
		UE::TUniqueLock Lock(Mutex);
		TGuardValue<bool> InCallback(bInCallback, true);
		for (const FTraceScope* Scope = FirstScope; Scope; Scope = Scope->NextRegistered)
		{
			Visitor(*Scope);
		}
	}

private:
	/**
	 * The lock is not recursive, so a registry call from inside a callback would wait on itself forever. Reports it
	 * and returns false, so the caller refuses the call and changes nothing.
	 */
	static bool EnsureNotInCallback()
	{
		return ensureMsgf(!bInCallback, TEXT("A trace provider or scope visitor called back into the trace scope registry, which is locked during the call; the call is refused."));
	}

	static void ApplyProvider(FTraceScope& Scope, const ITraceProvider* const ScopeProvider)
	{
		TGuardValue<bool> InCallback(bInCallback, true);
		const bool bEnable = ScopeProvider && ScopeProvider->ShouldEnableScope(Scope);
		// Release, after the provider is stored: a thread whose relaxed IsEnabled() reads this true and then fences
		// with acquire, as StartSpanInProvider does, also sees that store, so it never finds a null provider.
		Scope.bEnabled.store(bEnable, std::memory_order_release);
	}

	static void ApplyProviderToAll(const ITraceProvider* const ScopeProvider)
	{
		for (FTraceScope* Scope = FirstScope; Scope; Scope = Scope->NextRegistered)
		{
			ApplyProvider(*Scope, ScopeProvider);
		}
	}

	// Constant-initialized, so scopes in modules that start before this one is initialized still register safely.
	static inline constinit UE::FMutex Mutex;
	static inline constinit FTraceScope* FirstScope = nullptr;
	static inline constinit std::atomic<ITraceProvider*> Provider = nullptr;
	/** True on a thread while it runs ShouldEnableScope or a ForEachTraceScope visitor. */
	static inline constinit thread_local bool bInCallback = false;
};

FTraceScopeRegistration::FTraceScopeRegistration(FTraceScope& InScope)
	: Scope(InScope)
	, bRegistered(FTraceScopeRegistry::Register(InScope))
{
}

FTraceScopeRegistration::~FTraceScopeRegistration()
{
	if (bRegistered)
	{
		FTraceScopeRegistry::Unregister(Scope);
	}
}

} // UE::Online::Trace::Private

namespace UE::Online::Trace
{

ITraceProvider* GetTraceProvider()
{
	return Private::FTraceScopeRegistry::GetProvider();
}

ITraceProvider* SetTraceProvider(ITraceProvider* const Provider)
{
	return Private::FTraceScopeRegistry::SetProvider(Provider);
}

bool TrySetTraceProvider(ITraceProvider* const Provider)
{
	return Private::FTraceScopeRegistry::TrySetProvider(Provider);
}

void RefreshTraceScopes()
{
	Private::FTraceScopeRegistry::Refresh();
}

void ForEachTraceScope(const TFunctionRef<void(const FTraceScope&)> Visitor)
{
	Private::FTraceScopeRegistry::ForEach(Visitor);
}

} // UE::Online::Trace
