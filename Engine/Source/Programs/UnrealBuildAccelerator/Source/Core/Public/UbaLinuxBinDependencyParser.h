// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "UbaElf.h"
#include "UbaFunctional.h"
#include "UbaVector.h"
#include "UbaPlatform.h"
#include "UbaStringBuffer.h"

#if PLATFORM_WINDOWS
#include "UbaWinBinDependencyParser.h"
#elif PLATFORM_MAC
#include "UbaMacBinDependencyParser.h"
#endif

#if !defined(UBA_IS_DETOURED_INCLUDE)
#define TRUE_WRAPPER(func) func
#endif

#define UBA_FINDIMPORTS_DEBUG 0

namespace uba
{
	inline constexpr int PT_LOAD	= 1;	// Elf64_Phdr	Load segment into memory
	inline constexpr int PT_DYNAMIC = 2;	// Elf64_Phdr	Dynamic linker info
	inline constexpr int DT_NULL	= 0;	// Elf64_Dyn	End marker
	inline constexpr int DT_NEEDED	= 1;	// Elf64_Dyn	Dependency
	inline constexpr int DT_STRTAB	= 5;	// Elf64_Dyn	String table address
	inline constexpr int DT_STRSZ	= 10;	// Elf64_Dyn	String table size
	inline constexpr int DT_RPATH	= 15;	// Elf64_Dyn	Legacy library path
	inline constexpr int DT_RUNPATH = 29;	// Elf64_Dyn	Modern library path

	#if !PLATFORM_LINUX
	namespace linux {
	#else
	struct BinaryInfo
	{
	};
	#endif

	// Libraries with hard kernel / glibc / host-daemon ABI coupling.
	// These MUST NOT be transferred from coordinator to helper — shipping them
	// across hosts will break when the two sides have different kernel, glibc,
	// or host-service versions (e.g. libutil from glibc 2.39 on a 2.34 helper).
	constexpr StringView g_kernelBoundFiles[] =
	{
		// glibc family (syscall ABI, vDSO, NPTL, NSS — all coupled to the running kernel/glibc)
		TCV("ld-linux-x86-64.so"),
		TCV("ld-linux-aarch64.so"),
		TCV("libc.so"),
		TCV("libpthread.so"),
		TCV("libdl.so"),
		TCV("libm.so"),
		TCV("libresolv.so"),
		TCV("librt.so"),
		TCV("libutil.so"),
		TCV("libanl.so"),
		TCV("libnsl.so"),
		TCV("libthread_db.so"),
		TCV("libmvec.so"),
		TCV("libBrokenLocale.so"),
		TCV("libcrypt.so"),
		// Kernel-policy / syscall coupled. libselinux deliberately omitted — AOSP sbox ships its own copy (and libpcre2), helper system copy may ABI-mismatch.
		TCV("libcap.so"),
		TCV("libacl.so"),
		TCV("libattr.so"),
		// Host device / daemon coupled
		TCV("libudev.so"),
		TCV("libdbus-1.so"),
		TCV("libsystemd.so"),
	};

	// Libraries that are expected to exist on the helper and are skipped for
	// efficiency, but would not be inherently broken by transfer. If you hit an
	// ABI mismatch on one of these, consider either shipping it bundled with
	// your binary or moving it to g_kernelBoundFiles.
	constexpr StringView g_commonSystemFiles[] =
	{
		TCV("libstdc++.so"),
		TCV("libgcc_s.so"),
		TCV("libz.so"),
		TCV("libzstd.so"),
		TCV("libexpat.so"),
		TCV("libtinfo.so"),
		TCV("libdxil.so"),
		//TCV("libX11.so"),
		//TCV("libXext.so"),
		//TCV("libXcursor.so"),
		//TCV("libXi.so"),
		//TCV("libXfixes.so"),
		//TCV("libXrandr.so"),
		//TCV("libXss.so"),

		TCV("libglib-2.0.so"),
		TCV("libgobject-2.0.so"),
		TCV("libgio-2.0.so"),
		TCV("libgmodule-2.0.so"),
		TCV("libgthread-2.0.so"),
		TCV("libpcre.so"),
		// libpcre2- excluded — paired with libselinux above.

		TCV("libnspr4.so"),
		TCV("libplc4.so"),      // NSPR companion
		TCV("libplds4.so"),     // NSPR companion

		TCV("libnss3.so"),
		TCV("libsmime3.so"),
		TCV("libssl3.so"),
		TCV("libnssutil3.so"),
	};

	inline bool IsKnownSystemFile(const tchar* fileName)
	{
		StringView file = ToView(fileName);
		if (file.StartsWith(TCV("libnss_"), false))
			return true;

		// Strip numeric SONAME versions before comparing the library name.
		while (file.count)
		{
			u32 end = file.count;
			while (end && file[end - 1] >= '0' && file[end - 1] <= '9')
				--end;
			if (end == file.count || !end || file[end - 1] != '.')
				break;
			file.count = end - 1;
		}
		for (auto systemFile : g_kernelBoundFiles)
			if (file.Equals(systemFile, false))
				return true;
		for (auto systemFile : g_commonSystemFiles)
			if (file.Equals(systemFile, false))
				return true;
		return false;
	}

	inline bool ParseBinary(StringView filePath, StringView originalPath, BinaryInfo& outInfo, const Function<void(const tchar* import, bool isKnown, const tchar* const* loaderPaths)>& func, StringBufferBase& outError, bool includeSystemFiles = false)
	{
		#if UBA_FINDIMPORTS_DEBUG
		printf("FINDIMPORTS: %s\n", filePath.data);
		#endif

		UBA_ASSERT(filePath.IsTerminated());

		#if !PLATFORM_WINDOWS
		int fd = TRUE_WRAPPER(open)(filePath.data, O_RDONLY | O_CLOEXEC);
		if (fd == -1)
			return outError.Appendf("Open failed for file %s", filePath.data).ToFalse();

		auto closeFileHandle = MakeGuard([&]() { TRUE_WRAPPER(close)(fd); });
		struct stat sb;
		if (TRUE_WRAPPER(fstat)(fd, &sb) == -1)
			return outError.Appendf("Stat failed for file %s", filePath.data).ToFalse();

		u64 fileSize = u64(sb.st_size);

		auto mem = (u8*)mmap(nullptr, fileSize, PROT_READ, MAP_PRIVATE, fd, 0);
		if (mem == MAP_FAILED)
			return outError.Appendf("Mmap failed for file %s", filePath.data).ToFalse();
		auto unmap = MakeGuard([&]() { munmap(mem, fileSize); });
		#else
		HANDLE fileHandle = ::CreateFileW(filePath.data, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, 0);
		if (fileHandle == INVALID_HANDLE_VALUE)
			return true;
		auto closeFileHandle = MakeGuard([&]() { ::CloseHandle(fileHandle); });
		HANDLE fileMapping = ::CreateFileMappingW(fileHandle, NULL, PAGE_READONLY, 0, 0, NULL);
		if (!fileMapping)
			return false;
		auto closeMappingHandle = MakeGuard([&]() { ::CloseHandle(fileMapping); });
		u8* mem = (u8*)::MapViewOfFile(fileMapping, FILE_MAP_READ, 0, 0, 0);
		if (!mem)
			return false;
		auto unmap = MakeGuard([&]() { ::UnmapViewOfFile(mem); });
		LARGE_INTEGER fileSize2;
		if (!::GetFileSizeEx(fileHandle, &fileSize2))
			return false;
		u64 fileSize = u64(fileSize2.QuadPart);
		#endif

		auto ehdr = (Elf64FileHeader*)mem;
		if (fileSize < sizeof(*ehdr) || memcmp(ehdr->e_ident, ELFMAG, SELFMAG) != 0 || ehdr->e_ident[EI_CLASS] != ELFCLASS64)
			return outError.Append("Not a valid 64-bit ELF file").ToFalse();

		if (ehdr->e_phoff > fileSize || ehdr->e_phnum > (fileSize - ehdr->e_phoff) / sizeof(Elf64ProgramHeader))
			return outError.Append(TC("Invalid ELF program headers")).ToFalse();
		auto phdrs = (Elf64ProgramHeader*)(mem + ehdr->e_phoff);
		Elf64Dyn* dynamic = NULL;
		size_t dyn_count = 0;

		for (int i = 0; i < ehdr->e_phnum; ++i)
		{
			if (phdrs[i].p_type != PT_DYNAMIC)
				continue;
			Elf64Off dyn_offset = phdrs[i].p_offset;
			if (dyn_offset >= fileSize || phdrs[i].p_filesz > fileSize - dyn_offset)
				return outError.Appendf(TC("Dynamic offset out of file bounds!")).ToFalse();
			dynamic = (Elf64Dyn*)(mem + dyn_offset);			
			dyn_count = phdrs[i].p_filesz / sizeof(Elf64Dyn);
			break;
		}

		if (!dynamic)
			return outError.Appendf(TC("No PT_DYNAMIC segment found.")).ToFalse();
		if ((u8*)dynamic < mem || (u8*)dynamic >= mem + fileSize)
			return outError.Appendf(TC("Dynamic segment is out of file bounds!")).ToFalse();

		Elf64Addr strtab_addr = 0;
		u64 strsz = 0;
		const Elf64Dyn* searchPath = nullptr;

		for (size_t i = 0; i < dyn_count; ++i)
		{
			auto& dyn = dynamic[i];
			if (dyn.d_tag == DT_NULL)
			{
				dyn_count = i;
				break;
			}
			if (dyn.d_tag == DT_STRTAB)
				strtab_addr = dyn.d_un.d_ptr;
			else if (dyn.d_tag == DT_STRSZ)
				strsz = dyn.d_un.d_val;
			else if (dyn.d_tag == DT_RUNPATH || (dyn.d_tag == DT_RPATH && !searchPath))
				searchPath = &dyn;
		}

		u64 strOffset = fileSize;
		if (strtab_addr)
		{
			for (u32 i = 0; i != ehdr->e_phnum; ++i)
			{
				const auto& load = phdrs[i];
				u64 offset = strtab_addr - load.p_vaddr;
				if (load.p_type == PT_LOAD && strtab_addr >= load.p_vaddr && offset < load.p_filesz && load.p_offset < fileSize && offset < fileSize - load.p_offset)
				{
					strOffset = load.p_offset + offset;
					break;
				}
			}
		}
		else if (ehdr->e_shoff && ehdr->e_shoff <= fileSize && ehdr->e_shnum <= (fileSize - ehdr->e_shoff) / sizeof(Elf64SectionHeader))
		{
			auto shdrs = (Elf64SectionHeader*)(mem + ehdr->e_shoff);
			for (u32 i = 0; i != ehdr->e_shnum; ++i)
				if (shdrs[i].sh_type == SHT_STRTAB && shdrs[i].sh_flags == 0)
				{
					strOffset = shdrs[i].sh_offset;
					strsz = shdrs[i].sh_size;
					break;
				}
		}

		if (strOffset >= fileSize || strsz > fileSize - strOffset)
			return outError.Append(TC("Invalid ELF string table")).ToFalse();
		char* strtab = (char*)mem + strOffset;
		// A terminating NUL bounds all strings in the table, including suffix references.
		bool sizedTable = strsz != 0;
		if (!sizedTable)
			strsz = fileSize - strOffset;
		if (sizedTable && strtab[strsz - 1])
			return outError.Append(TC("Unterminated ELF string table")).ToFalse();

		Vector<TString> directories;
		if (searchPath)
		{
			if (searchPath->d_un.d_val >= strsz)
				return outError.Append(TC("Invalid ELF search path offset")).ToFalse();
			char* begin = strtab + searchPath->d_un.d_val;
			char* end = sizedTable ? begin + strlen(begin) : (char*)memchr(begin, 0, strsz - searchPath->d_un.d_val);
			if (!end)
				return outError.Append(TC("Unterminated ELF search path")).ToFalse();
			bool driveRoot = IsWindows && originalPath.count == 3 && originalPath[1] == ':';
			if (originalPath.count > 1 && !driveRoot && (originalPath.Last() == '/' || originalPath.Last() == PathSeparator))
				--originalPath.count;
			if (originalPath.IsEmpty())
				originalPath = TCV(".");
			auto originSize = [](StringView path) -> u32
				{
					if (path.count < 7 || path[0] != '$')
						return 0;
					if (path.count >= 9 && path.SubStr(0, 9).Equals(TCV("${ORIGIN}"), false))
						return 9;
					if (!path.SubStr(0, 7).Equals(TCV("$ORIGIN"), false))
						return 0;
					tchar next = path.count > 7 ? path[7] : 0;
					return (next >= 'A' && next <= 'Z') || (next >= 'a' && next <= 'z') || (next >= '0' && next <= '9') || next == '_' ? 0 : 7;
				};
			char* pathBegin = begin;
			while (pathBegin < end)
			{
				char* pathEnd = strchr(pathBegin, ':');
				if (!pathEnd)
					pathEnd = end;
				#if PLATFORM_WINDOWS
				StringBuffer temp;
				temp.Append(pathBegin, u32(pathEnd - pathBegin));
				StringView loaderPath(temp);
				#else
				StringView loaderPath(pathBegin, pathEnd - pathBegin);
				#endif

				TString& resolved = directories.emplace_back();
				u32 literal = 0;
				for (u32 i = 0; i < loaderPath.count;)
				{
					if (u32 size = originSize(loaderPath.Skip(i)))
					{
						resolved.append(loaderPath.data + literal, i - literal);
						resolved.append(originalPath.data, originalPath.count);
						i += size;
						literal = i;
					}
					else if (!i && loaderPath[0] != '/') // Relative entries require the process working directory.
						break;
					else
						++i;
				}
				resolved.append(loaderPath.data + literal, loaderPath.count - literal);

				#if UBA_FINDIMPORTS_DEBUG
				printf("  SEARCH_PATH: %s\n", directories.back().c_str());
				#endif

				if (pathEnd == end)
					break;
				pathBegin = pathEnd + 1;
			}
		}
		// Build pointers after the strings have reached their final addresses.
		const tchar* localPaths[16];
		const tchar** paths = localPaths;
		Vector<const tchar*> overflow;
		if (directories.size() >= sizeof_array(localPaths))
		{
			overflow.resize(directories.size() + 1);
			paths = overflow.data();
		}
		for (u64 i = 0; i != directories.size(); ++i)
			paths[i] = directories[i].c_str();
		paths[directories.size()] = nullptr;

		for (size_t i = 0; i != dyn_count; ++i)
		{
			const auto& dyn = dynamic[i];
			if (dyn.d_tag != DT_NEEDED || dyn.d_un.d_val >= strsz)
				continue;
			const char* name = strtab + dyn.d_un.d_val;
			if (!sizedTable && !memchr(name, 0, strsz - dyn.d_un.d_val))
				return outError.Append(TC("Unterminated ELF import")).ToFalse();
			#if PLATFORM_WINDOWS
			StringBuffer<> temp;
			temp.Append(name);
			const tchar* file = temp.data;
			#else
			const tchar* file = name;
			#endif
			bool isKnown = IsKnownSystemFile(file);
			if (includeSystemFiles || !isKnown)
				func(file, isKnown, paths);
		}
		return true;
	}

	#if !PLATFORM_LINUX
	}
	#endif

}
