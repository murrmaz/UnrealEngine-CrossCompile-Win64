// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "QueryEngine/Fiber.h"

#include "Misc/AssertionMacros.h"
#include "Templates/UnrealTemplate.h"
#include "Windows/WindowsHWrapper.h"

static thread_local FFiber* GCurrentFiber = nullptr;

FFiber::FFiber(TUniqueFunction<void()>&& InBody)
	: Body(MoveTemp(InBody))
{
	Handle = ::CreateFiber(0, &FFiber::FiberMain, this);
	check(Handle);
}

FFiber::~FFiber()
{
	check(GCurrentFiber != this);
	::DeleteFiber(Handle);
}

void FFiber::Restart()
{
	check(bFinished);
	bFinished = false;
}

void FFiber::Resume()
{
	check(!bFinished);

	if (!::IsThreadAFiber())
	{
		::ConvertThreadToFiber(nullptr);
	}

	ResumedFrom = ::GetCurrentFiber();
	PreviousFiber = GCurrentFiber;
	GCurrentFiber = this;

	::SwitchToFiber(Handle);
}

void FFiber::Suspend()
{
	FFiber* Fiber = GCurrentFiber;
	check(Fiber);

	GCurrentFiber = Fiber->PreviousFiber;
	::SwitchToFiber(Fiber->ResumedFrom);
}

void FFiber::FiberMain(void* Parameter)
{
	FFiber* Fiber = static_cast<FFiber*>(Parameter);

	// Returning from here would exit the thread. One that finished is resumed after Restart.
	for (;;)
	{
		Fiber->Body();
		Fiber->bFinished = true;
		Suspend();
	}
}
