// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "UbaPlatform.h"
#include "UbaStringBuffer.h"

namespace uba
{
	class Logger;

	// Keep this alive until all users of the selected root directory have shut down.
	class DirectoryPool
	{
	public:
		DirectoryPool() = default;
		DirectoryPool(const DirectoryPool&) = delete;
		DirectoryPool& operator=(const DirectoryPool&) = delete;
		~DirectoryPool();

		bool Acquire(Logger& logger, StringView poolDir, StringBufferBase& rootDir);

	private:
		#if PLATFORM_WINDOWS
		HANDLE m_lock = INVALID_HANDLE_VALUE;
		#else
		int m_lock = -1;
		#endif
	};
}
