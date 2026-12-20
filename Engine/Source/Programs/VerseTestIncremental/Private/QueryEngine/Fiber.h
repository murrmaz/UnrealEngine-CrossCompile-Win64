// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Templates/Function.h"

// Runs its body on a stack of its own
class FFiber
{
public:
	explicit FFiber(TUniqueFunction<void()>&& InBody);
	~FFiber();

	FFiber(const FFiber&) = delete;
	FFiber& operator=(const FFiber&) = delete;

	void Resume();

	// Of one that finished: the next Resume runs the body again, on the same stack
	void Restart();

	static void Suspend();

	bool IsFinished() const { return bFinished; }

private:
	static void FiberMain(void* Parameter);

	TUniqueFunction<void()> Body;

	// The OS fiber, which has the stack
	void* Handle = nullptr;

	// OS fiber that called Resume
	void* ResumedFrom = nullptr;

	// Fiber running when Resume was called
	FFiber* PreviousFiber = nullptr;

	bool bFinished = false;
};
